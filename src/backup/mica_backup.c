/*
 * mica_backup.c - consistent backups and validated restores.
 *
 * Backup format (all integers little-endian):
 *
 *   header, 40 bytes
 *      0  8  signature "MICABKUP\0"
 *      8  4  format version
 *     12  4  page size
 *     16  8  page count
 *     24  8  database id
 *     32  4  crc32 of bytes [0,32)
 *     36  4  reserved
 *   pages, page_count * page_size bytes, in page order
 *   footer, 16 bytes
 *      0  8  signature "MICAEND\0"
 *      8  4  crc32 of every page byte
 *     12  4  reserved
 *
 * A backup is taken after a checkpoint, while the writer lock is held, so
 * it always represents a committed state.  Restoring validates the
 * signatures, the version, the sizes, every page checksum and the trailing
 * checksum, then runs a full integrity check on the restored database and
 * removes it again if that check fails.
 */
#include "mica_internal.h"

#include <stdlib.h>

#define BACKUP_HDR MICA_BACKUP_HDR
#define BACKUP_FTR 16

static int write_all(int fd, const void *buf, size_t len, uint64_t off, mica_err *err) {
    return mica_os_pwrite(fd, buf, len, off, err);
}

int mica_backup_locked(mica_db *db, const char *path, mica_err *err) {
    if (!db || !path) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (db->read_only)
        return mica_err_set(err, MICA_ERR_READONLY, "cannot back up a read-only database");
    if (db->txn_active)
        return mica_err_set(err, MICA_ERR_TXN_ACTIVE,
                            "commit or roll back the open transaction before a backup");

    /* Make the main file complete and the log empty first. */
    int rc = mica_pager_flush(db->pager, err);
    if (rc == MICA_OK && db->wal) rc = mica_wal_truncate(db->wal, err);
    if (rc != MICA_OK) return rc;

    uint64_t page_count = 0, db_id = db->pager->db_id;
    rc = mica_db_hdr_get(db, MICA_VIEW_COMMITTED, MICA_HDR_PAGECOUNT, &page_count, err);
    if (rc != MICA_OK) return rc;
    if (page_count < 2)
        return mica_err_set(err, MICA_ERR_CORRUPT, "database has no pages to back up");

    size_t plen = strlen(path);
    char *tmp = (char *)mica_malloc(plen + 16);
    if (!tmp) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    memcpy(tmp, path, plen);
    tmp[plen] = '\0';
    int fd = -1;
    rc = mica_os_mkstemp_path(tmp, plen + 16, &fd);
    if (rc != MICA_OK) {
        mica_mfree(tmp);
        return mica_err_set(err, MICA_ERR_IO, "cannot create a temporary file for '%s'",
                            path);
    }

    uint32_t ps = db->pager->page_size;
    uint8_t hdr[BACKUP_HDR];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, MICA_BACKUP_MAGIC, 8);
    mica_wr32(hdr + 8, MICA_BACKUP_VERSION);
    mica_wr32(hdr + 12, ps);
    mica_wr64(hdr + 16, page_count);
    mica_wr64(hdr + 24, db_id);
    mica_wr32(hdr + 32, mica_crc32(0, hdr, 32));

    uint64_t off = 0;
    rc = write_all(fd, hdr, sizeof(hdr), off, err);
    off += sizeof(hdr);

    uint8_t *page = (uint8_t *)mica_malloc(ps);
    if (!page) rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    uint32_t crc = 0;
    for (uint64_t i = 0; rc == MICA_OK && i < page_count; i++) {
        uint64_t src_off = i * (uint64_t)ps;
        rc = mica_os_pread(db->pager->fd, page, ps, src_off, err);
        if (rc != MICA_OK) break;
        crc = mica_crc32(crc, page, ps);
        rc = write_all(fd, page, ps, off, err);
        off += ps;
    }
    mica_mfree(page);

    if (rc == MICA_OK) {
        uint8_t ftr[BACKUP_FTR];
        memset(ftr, 0, sizeof(ftr));
        memcpy(ftr, MICA_BACKUP_END, 8);
        mica_wr32(ftr + 8, crc);
        rc = write_all(fd, ftr, sizeof(ftr), off, err);
        off += sizeof(ftr);
    }
    if (rc == MICA_OK) rc = mica_os_fsync(fd, err);
    mica_os_close(fd);
    if (rc == MICA_OK) rc = mica_os_rename(tmp, path, err);
    if (rc == MICA_OK) rc = mica_os_sync_dir(path, err);
    if (rc != MICA_OK) mica_os_unlink(tmp);
    mica_mfree(tmp);
    return rc;
}

int mica_backup(mica_db *db, const char *path, mica_err *err) {
    if (!db || !path) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_backup_locked(db, path, err);
    mica_db_unlock(db);
    return rc;
}

int mica_restore(const char *backup_path, const char *db_path, mica_err *err) {
    if (!backup_path || !db_path)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");

    int exists = 0;
    mica_os_exists(db_path, &exists);
    if (exists)
        return mica_err_set(err, MICA_ERR_EXISTS,
                            "'%s' already exists; restore into a new file", db_path);
    char *walp = mica_wal_path(db_path);
    if (walp) {
        mica_os_exists(walp, &exists);
        mica_mfree(walp);
        if (exists)
            return mica_err_set(err, MICA_ERR_EXISTS,
                                "a write-ahead log already exists for '%s'; remove it first",
                                db_path);
    }

    int fd = -1;
    int rc = mica_os_open_ro(backup_path, &fd, err);
    if (rc != MICA_OK) return rc;

    uint64_t fsize = 0;
    rc = mica_os_fsize(fd, &fsize, err);
    if (rc != MICA_OK) {
        mica_os_close(fd);
        return rc;
    }
    if (fsize < BACKUP_HDR + BACKUP_FTR) {
        mica_os_close(fd);
        return mica_err_set(err, MICA_ERR_FORMAT, "'%s' is too small to be a backup",
                            backup_path);
    }
    uint8_t hdr[BACKUP_HDR];
    rc = mica_os_pread(fd, hdr, sizeof(hdr), 0, err);
    if (rc != MICA_OK) {
        mica_os_close(fd);
        return rc;
    }
    if (memcmp(hdr, MICA_BACKUP_MAGIC, 8) != 0) {
        mica_os_close(fd);
        return mica_err_set(err, MICA_ERR_FORMAT, "'%s' is not a MicaDB backup",
                            backup_path);
    }
    uint32_t version = mica_rd32(hdr + 8);
    if (version != MICA_BACKUP_VERSION) {
        mica_os_close(fd);
        return mica_err_set(err, MICA_ERR_VERSION, "backup format version %u is not "
                                                   "supported",
                            version);
    }
    uint32_t ps = mica_rd32(hdr + 12);
    uint64_t page_count = mica_rd64(hdr + 16);
    if (mica_rd32(hdr + 32) != mica_crc32(0, hdr, 32)) {
        mica_os_close(fd);
        return mica_err_set(err, MICA_ERR_CHECKSUM, "backup header checksum mismatch");
    }
    if (ps < MICA_MIN_PAGE_SIZE || ps > MICA_MAX_PAGE_SIZE || (ps & (ps - 1)) != 0) {
        mica_os_close(fd);
        return mica_err_set(err, MICA_ERR_FORMAT, "backup declares an invalid page size %u",
                            ps);
    }
    if (page_count < 2 || page_count > (UINT64_MAX - BACKUP_HDR - BACKUP_FTR) / ps) {
        mica_os_close(fd);
        return mica_err_set(err, MICA_ERR_FORMAT, "backup declares an invalid page count");
    }
    uint64_t expect_size = BACKUP_HDR + page_count * (uint64_t)ps + BACKUP_FTR;
    if (expect_size != fsize) {
        mica_os_close(fd);
        return mica_err_set(err, MICA_ERR_FORMAT,
                            "backup is %llu bytes but its header describes %llu",
                            (unsigned long long)fsize, (unsigned long long)expect_size);
    }

    size_t plen = strlen(db_path);
    char *tmp = (char *)mica_malloc(plen + 16);
    if (!tmp) {
        mica_os_close(fd);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    }
    memcpy(tmp, db_path, plen);
    tmp[plen] = '\0';
    int out = -1;
    rc = mica_os_mkstemp_path(tmp, plen + 16, &out);
    if (rc != MICA_OK) {
        mica_mfree(tmp);
        mica_os_close(fd);
        return mica_err_set(err, MICA_ERR_IO, "cannot create '%s'", db_path);
    }

    uint8_t *page = (uint8_t *)mica_malloc(ps);
    if (!page) rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    uint32_t crc = 0;
    uint64_t off = BACKUP_HDR;
    for (uint64_t i = 0; rc == MICA_OK && i < page_count; i++) {
        rc = mica_os_pread(fd, page, ps, off, err);
        if (rc != MICA_OK) break;
        /* Each page must carry a valid checksum and know its own number. */
        int vrc = mica_page_verify(page, ps, i, err);
        if (vrc != MICA_OK) {
            rc = vrc;
            break;
        }
        crc = mica_crc32(crc, page, ps);
        rc = mica_os_pwrite(out, page, ps, i * (uint64_t)ps, err);
        off += ps;
    }
    mica_mfree(page);

    if (rc == MICA_OK) {
        uint8_t ftr[BACKUP_FTR];
        rc = mica_os_pread(fd, ftr, sizeof(ftr), off, err);
        if (rc == MICA_OK) {
            if (memcmp(ftr, MICA_BACKUP_END, 8) != 0)
                rc = mica_err_set(err, MICA_ERR_FORMAT, "backup is truncated");
            else if (mica_rd32(ftr + 8) != crc)
                rc = mica_err_set(err, MICA_ERR_CHECKSUM,
                                  "backup payload checksum mismatch");
        }
    }
    mica_os_close(fd);
    if (rc == MICA_OK) rc = mica_os_fsync(out, err);
    mica_os_close(out);
    if (rc == MICA_OK) rc = mica_os_rename(tmp, db_path, err);
    if (rc == MICA_OK) rc = mica_os_sync_dir(db_path, err);
    if (rc != MICA_OK) {
        mica_os_unlink(tmp);
        mica_mfree(tmp);
        return rc;
    }
    mica_mfree(tmp);

    /* The restored file must pass a full integrity check. */
    mica_config cfg;
    mica_config_default(&cfg);
    cfg.read_only = 1;
    cfg.create_if_missing = 0;
    mica_db *db = NULL;
    rc = mica_open(db_path, &cfg, &db, err);
    if (rc != MICA_OK) {
        mica_os_unlink(db_path);
        return rc;
    }
    mica_check_report rep;
    int crc2 = mica_check(db, &rep, err);
    int ok = (crc2 == MICA_OK && rep.ok);
    if (!ok && crc2 == MICA_OK)
        mica_err_set(err, MICA_ERR_CORRUPT,
                     "the restored database failed its integrity check");
    mica_check_report_free(&rep);
    mica_close(db, NULL);
    if (!ok) {
        mica_os_unlink(db_path);
        return err && err->code ? err->code : MICA_ERR_CORRUPT;
    }
    return MICA_OK;
}
