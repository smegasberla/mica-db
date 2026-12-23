/*
 * mica_wal.c - write ahead log and crash recovery.
 *
 * The log is a physical redo log of whole page images.  A transaction
 * appends one record per modified page followed by a commit record; only
 * when the commit record is present does recovery apply the pages.  Because
 * a record carries the complete page, replay is idempotent: applying the
 * log twice, or applying it to a file that already received some of the
 * pages, converges on the same state.
 *
 * Recovery is two pass.  The first pass validates every record checksum and
 * finds the end of the last complete transaction; the second pass replays
 * the page images of committed transactions directly into the main file.
 * Incomplete transactions (a torn tail, or records without a commit record)
 * are simply ignored - they were never visible to anyone.
 */
#include "mica_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#define WAL_IOV_PAGES 64

static void wal_header_write(uint8_t *hdr, uint32_t page_size, uint64_t db_id) {
    memset(hdr, 0, MICA_WAL_HDR_SIZE);
    memcpy(hdr, MICA_WAL_MAGIC, 8);
    mica_wr32(hdr + 8, MICA_WAL_VERSION);
    mica_wr32(hdr + 12, page_size);
    mica_wr64(hdr + 16, db_id);
    mica_wr32(hdr + 24, mica_crc32(0, hdr, 24));
}

/* `db_id_out` receives the id stored in the log header. */
static int wal_header_check(const uint8_t *hdr, uint32_t expect_page_size,
                            uint64_t *db_id_out, mica_err *err) {
    if (memcmp(hdr, MICA_WAL_MAGIC, 8) != 0)
        return mica_err_set(err, MICA_ERR_CORRUPT, "write-ahead log has a bad signature");
    uint32_t version = mica_rd32(hdr + 8);
    if (version != MICA_WAL_VERSION)
        return mica_err_set(err, MICA_ERR_VERSION,
                            "write-ahead log version %u is not supported", version);
    uint32_t ps = mica_rd32(hdr + 12);
    if (ps != expect_page_size)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "write-ahead log page size %u does not match the database "
                            "page size %u",
                            ps, expect_page_size);
    if (mica_rd32(hdr + 24) != mica_crc32(0, hdr, 24))
        return mica_err_set(err, MICA_ERR_CHECKSUM, "write-ahead log header is corrupt");
    if (db_id_out) *db_id_out = mica_rd64(hdr + 16);
    return MICA_OK;
}

static void record_header_write(uint8_t *hdr, uint32_t type, uint32_t payload_len,
                                uint64_t txn_id, uint64_t pgno, const void *payload) {
    mica_wr32(hdr + 0, MICA_WAL_REC_MAGIC);
    mica_wr32(hdr + 4, type);
    mica_wr32(hdr + 8, payload_len);
    mica_wr32(hdr + 12, 0);
    mica_wr64(hdr + 16, txn_id);
    mica_wr64(hdr + 24, pgno);
    uint32_t crc = mica_crc32(0, hdr, 12);
    crc = mica_crc32(crc, hdr + 16, 16);
    if (payload_len) crc = mica_crc32(crc, payload, payload_len);
    mica_wr32(hdr + 12, crc);
}

static int record_header_check(const uint8_t *hdr, uint32_t page_size, uint32_t *type,
                               uint32_t *payload_len, uint64_t *txn_id, uint64_t *pgno,
                               const uint8_t *payload, mica_err *err) {
    if (mica_rd32(hdr + 0) != MICA_WAL_REC_MAGIC)
        return mica_err_set(err, MICA_ERR_CORRUPT, "record magic mismatch");
    *type = mica_rd32(hdr + 4);
    *payload_len = mica_rd32(hdr + 8);
    *txn_id = mica_rd64(hdr + 16);
    *pgno = mica_rd64(hdr + 24);
    if (*type == MICA_WAL_REC_PAGE) {
        if (*payload_len != page_size)
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "page record length %u does not match page size %u",
                                *payload_len, page_size);
    } else if (*type == MICA_WAL_REC_COMMIT) {
        if (*payload_len != 0)
            return mica_err_set(err, MICA_ERR_CORRUPT, "commit record carries a payload");
    } else {
        return mica_err_set(err, MICA_ERR_CORRUPT, "unknown record type %u", *type);
    }
    uint32_t stored = mica_rd32(hdr + 12);
    uint32_t crc = mica_crc32(0, hdr, 12);
    crc = mica_crc32(crc, hdr + 16, 16);
    if (*payload_len) crc = mica_crc32(crc, payload, *payload_len);
    if (stored != crc)
        return mica_err_set(err, MICA_ERR_CHECKSUM, "record checksum mismatch");
    return MICA_OK;
}

char *mica_wal_path(const char *db_path) {
    size_t n = strlen(db_path);
    char *p = (char *)mica_malloc(n + 5);
    if (!p) return NULL;
    memcpy(p, db_path, n);
    memcpy(p + n, MICA_WAL_EXTENSION, 5);
    return p;
}

int mica_wal_open(const char *db_path, uint32_t page_size, uint64_t db_id, int create,
                  mica_wal **out, mica_err *err) {
    if (!db_path || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *out = NULL;
    char *path = mica_wal_path(db_path);
    if (!path) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");

    int fd = -1;
    int rc = mica_os_open_rw(path, create, &fd, err);
    if (rc != MICA_OK) {
        if (!create && err && err->code == MICA_ERR_IO) {
            /* Distinguish "absent" from "unreadable". */
            int exists = 0;
            mica_os_exists(path, &exists);
            if (!exists) {
                mica_mfree(path);
                return mica_err_set(err, MICA_ERR_NOT_FOUND, "no write-ahead log");
            }
        }
        mica_mfree(path);
        return rc;
    }

    mica_wal *w = (mica_wal *)mica_calloc(1, sizeof(mica_wal));
    if (!w) {
        mica_os_close(fd);
        mica_mfree(path);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    }
    w->fd = fd;
    w->path = path;
    w->page_size = page_size;
    w->db_id = db_id;
    w->synced = 1;
    w->opened = 1;

    uint64_t size = 0;
    rc = mica_os_fsize(fd, &size, err);
    if (rc != MICA_OK) goto fail;

    if (size == 0) {
        uint8_t hdr[MICA_WAL_HDR_SIZE];
        wal_header_write(hdr, page_size, w->db_id);
        rc = mica_os_pwrite(fd, hdr, sizeof(hdr), 0, err);
        if (rc != MICA_OK) goto fail;
        rc = mica_os_fsync(fd, err);
        if (rc != MICA_OK) goto fail;
        w->size = MICA_WAL_HDR_SIZE;
    } else if (size < MICA_WAL_HDR_SIZE) {
        /* A torn header can only come from a crash while the log was being
         * reset, which happens after a checkpoint: nothing is lost. */
        uint8_t hdr[MICA_WAL_HDR_SIZE];
        wal_header_write(hdr, page_size, w->db_id);
        rc = mica_os_pwrite(fd, hdr, sizeof(hdr), 0, err);
        if (rc == MICA_OK) rc = mica_os_ftruncate(fd, MICA_WAL_HDR_SIZE, err);
        if (rc == MICA_OK) rc = mica_os_fsync(fd, err);
        if (rc != MICA_OK) goto fail;
        w->size = MICA_WAL_HDR_SIZE;
    } else {
        uint8_t hdr[MICA_WAL_HDR_SIZE];
        rc = mica_os_pread(fd, hdr, sizeof(hdr), 0, err);
        if (rc != MICA_OK) goto fail;
        uint64_t found_id = 0;
        rc = wal_header_check(hdr, page_size, &found_id, err);
        if (rc == MICA_OK && found_id != db_id) {
            /* The log belongs to a different database file (or to a database
             * that has been replaced).  Replaying it would corrupt this one,
             * so it is discarded. */
            rc = mica_err_set(err, MICA_ERR_FORMAT,
                              "write-ahead log belongs to another database");
            goto stale;
        }
        if (rc != MICA_OK) {
            if (size <= (uint64_t)page_size) {
                /* Small file with an unusable header: treat it as an empty
                 * log and start over rather than refusing to open. */
                mica_err_clear(err);
                uint8_t fresh[MICA_WAL_HDR_SIZE];
                wal_header_write(fresh, page_size, w->db_id);
                rc = mica_os_pwrite(fd, fresh, sizeof(fresh), 0, err);
                if (rc == MICA_OK) rc = mica_os_ftruncate(fd, MICA_WAL_HDR_SIZE, err);
                if (rc == MICA_OK) rc = mica_os_fsync(fd, err);
                if (rc != MICA_OK) goto fail;
                w->size = MICA_WAL_HDR_SIZE;
            } else {
                goto fail;
            }
        } else {
            w->size = size;
        }
    }
    *out = w;
    return MICA_OK;

stale:
    /* Start a clean log bound to this database. */
    {
        uint8_t fresh[MICA_WAL_HDR_SIZE];
        wal_header_write(fresh, page_size, w->db_id);
        rc = mica_os_pwrite(fd, fresh, sizeof(fresh), 0, err);
        if (rc == MICA_OK) rc = mica_os_ftruncate(fd, MICA_WAL_HDR_SIZE, err);
        if (rc == MICA_OK) rc = mica_os_fsync(fd, err);
        if (rc != MICA_OK) goto fail;
        w->size = MICA_WAL_HDR_SIZE;
        w->records = 0;
        w->committed = 0;
        mica_err_clear(err);
        *out = w;
        return MICA_OK;
    }

fail:
    mica_mfree(w->path);
    mica_mfree(w);
    mica_os_close(fd);
    return rc;
}

void mica_wal_close(mica_wal *w) {
    if (!w) return;
    if (w->fd >= 0) mica_os_close(w->fd);
    mica_mfree(w->path);
    mica_mfree(w);
}

uint64_t mica_wal_size(mica_wal *w) { return w ? w->size : 0; }

int mica_wal_sync(mica_wal *w, mica_err *err) {
    if (!w || w->synced) return MICA_OK;
    if (mica_os_fsync(w->fd, err) != MICA_OK) return MICA_ERR_IO;
    w->synced = 1;
    return MICA_OK;
}

int mica_wal_truncate(mica_wal *w, mica_err *err) {
    if (!w) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    uint8_t hdr[MICA_WAL_HDR_SIZE];
    wal_header_write(hdr, w->page_size, w->db_id);
    if (mica_os_ftruncate(w->fd, 0, err) != MICA_OK) return MICA_ERR_IO;
    if (mica_os_pwrite(w->fd, hdr, sizeof(hdr), 0, err) != MICA_OK) return MICA_ERR_IO;
    if (mica_os_fsync(w->fd, err) != MICA_OK) return MICA_ERR_IO;
    w->size = MICA_WAL_HDR_SIZE;
    w->records = 0;
    w->committed = 0;
    w->synced = 1;
    return MICA_OK;
}

int mica_wal_append_commit(mica_wal *w, mica_page **pages, size_t npages,
                           uint64_t txn_id, int sync, mica_err *err) {
    if (!w) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    uint64_t off = w->size;

    for (size_t done = 0; done < npages; done += WAL_IOV_PAGES) {
        size_t cnt = npages - done;
        if (cnt > WAL_IOV_PAGES) cnt = WAL_IOV_PAGES;
        uint8_t hdrs[WAL_IOV_PAGES][MICA_WAL_REC_HDR];
        struct iovec iov[2 * WAL_IOV_PAGES];
        for (size_t i = 0; i < cnt; i++) {
            mica_page *pg = pages[done + i];
            record_header_write(hdrs[i], MICA_WAL_REC_PAGE, w->page_size, txn_id, pg->pgno,
                                pg->data);
            iov[2 * i].iov_base = hdrs[i];
            iov[2 * i].iov_len = MICA_WAL_REC_HDR;
            iov[2 * i + 1].iov_base = pg->data;
            iov[2 * i + 1].iov_len = w->page_size;
        }
        size_t bytes = cnt * (MICA_WAL_REC_HDR + (size_t)w->page_size);
        if (mica_os_pwritev(w->fd, iov, (int)(2 * cnt), off, err) != MICA_OK)
            return MICA_ERR_IO;
        off += bytes;
        /* The fault injector may have torn the write; keep the recorded
         * size in step with what was requested so a later recovery sees the
         * log the way the writer believed it to be. */
        w->size = off;
        w->records += cnt;
    }

    uint8_t chdr[MICA_WAL_REC_HDR];
    record_header_write(chdr, MICA_WAL_REC_COMMIT, 0, txn_id, (uint64_t)npages, NULL);
    if (mica_os_pwrite(w->fd, chdr, sizeof(chdr), off, err) != MICA_OK) return MICA_ERR_IO;
    w->size = off + MICA_WAL_REC_HDR;
    w->records++;
    w->committed++;
    w->synced = 0;

    if (sync) return mica_wal_sync(w, err);
    return MICA_OK;
}

/* =========================================================================
 * Recovery
 * ====================================================================== */

int mica_wal_recover(mica_wal *w, mica_pager *p, mica_err *err) {
    if (!w || !p) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (w->size <= MICA_WAL_HDR_SIZE) {
        /* Nothing logged: make sure a stale tail cannot confuse a later
         * open, then report success. */
        if (w->size != MICA_WAL_HDR_SIZE) return mica_wal_truncate(w, err);
        return MICA_OK;
    }

    uint8_t *payload = (uint8_t *)mica_malloc(w->page_size);
    if (!payload) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory in recovery");

    /* ---- pass 1: find the end of the last committed transaction ---- */
    uint64_t off = MICA_WAL_HDR_SIZE;
    uint64_t valid_end = MICA_WAL_HDR_SIZE;
    uint64_t txn_id = 0;
    uint64_t txn_start = 0;
    uint64_t page_records = 0;
    int in_txn = 0;
    int rc = MICA_OK;

    while (off + MICA_WAL_REC_HDR <= w->size) {
        uint8_t hdr[MICA_WAL_REC_HDR];
        if (mica_os_pread(w->fd, hdr, sizeof(hdr), off, err) != MICA_OK) {
            rc = MICA_ERR_IO;
            goto done;
        }
        uint32_t type = mica_rd32(hdr + 4);
        uint32_t plen = mica_rd32(hdr + 8);
        if (mica_rd32(hdr + 0) != MICA_WAL_REC_MAGIC) break; /* torn tail */
        if (type == MICA_WAL_REC_PAGE && plen == w->page_size) {
            if (mica_os_pread(w->fd, payload, plen, off + MICA_WAL_REC_HDR, err) != MICA_OK) {
                rc = MICA_ERR_IO;
                goto done;
            }
        }
        uint32_t rtype, rlen;
        uint64_t rtxn, rpgno;
        if (record_header_check(hdr, w->page_size, &rtype, &rlen, &rtxn, &rpgno, payload,
                                err) != MICA_OK)
            break; /* the tail is damaged: everything after it is suspect */
        if (rtype == MICA_WAL_REC_PAGE) {
            if (!in_txn) {
                in_txn = 1;
                txn_id = rtxn;
                txn_start = off;
            } else if (rtxn != txn_id) {
                break; /* interleaved transactions are never produced */
            }
            page_records++;
            off += MICA_WAL_REC_HDR + rlen;
        } else {
            if (!in_txn || rtxn != txn_id) break; /* commit without a transaction */
            off += MICA_WAL_REC_HDR;
            valid_end = off;
            in_txn = 0;
            (void)txn_start;
        }
    }

    if (valid_end == MICA_WAL_HDR_SIZE) {
        /* Only an incomplete transaction is present: discard it. */
        rc = mica_wal_truncate(w, err);
        goto done;
    }

    /* ---- pass 2: replay committed page images ---- */
    {
        uint64_t limit = p->file_pages + page_records + 1;
        off = MICA_WAL_HDR_SIZE;
        while (off < valid_end) {
            uint8_t hdr[MICA_WAL_REC_HDR];
            if (mica_os_pread(w->fd, hdr, sizeof(hdr), off, err) != MICA_OK) {
                rc = MICA_ERR_IO;
                goto done;
            }
            uint32_t type = mica_rd32(hdr + 4);
            uint32_t plen = mica_rd32(hdr + 8);
            uint64_t pgno = mica_rd64(hdr + 24);
            if (type == MICA_WAL_REC_PAGE) {
                if (mica_os_pread(w->fd, payload, plen, off + MICA_WAL_REC_HDR, err) !=
                    MICA_OK) {
                    rc = MICA_ERR_IO;
                    goto done;
                }
                uint32_t rtype, rlen;
                uint64_t rtxn, rpgno;
                if (record_header_check(hdr, w->page_size, &rtype, &rlen, &rtxn, &rpgno,
                                        payload, err) != MICA_OK) {
                    rc = err ? err->code : MICA_ERR_CORRUPT;
                    goto done;
                }
                if (pgno >= limit) {
                    rc = mica_err_set(err, MICA_ERR_CORRUPT,
                                      "log references page %llu beyond any plausible "
                                      "database size",
                                      (unsigned long long)pgno);
                    goto done;
                }
                int vrc = mica_page_verify(payload, w->page_size, pgno, err);
                if (vrc != MICA_OK) {
                    rc = vrc;
                    goto done;
                }
                if (mica_pager_write_raw(p, pgno, payload, err) != MICA_OK) {
                    rc = MICA_ERR_IO;
                    goto done;
                }
                off += MICA_WAL_REC_HDR + plen;
            } else {
                off += MICA_WAL_REC_HDR;
            }
        }
    }

    if (mica_os_fsync(p->fd, err) != MICA_OK) {
        rc = MICA_ERR_IO;
        goto done;
    }
    rc = mica_wal_truncate(w, err);

done:
    mica_mfree(payload);
    return rc;
}

/* =========================================================================
 * Diagnostics
 * ====================================================================== */

int mica_wal_inspect(const char *db_path, uint32_t page_size, mica_wal_info *out,
                     mica_err *err) {
    if (!db_path || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    memset(out, 0, sizeof(*out));
    char *path = mica_wal_path(db_path);
    if (!path) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    int exists = 0;
    mica_os_exists(path, &exists);
    if (!exists) {
        mica_mfree(path);
        return MICA_OK;
    }
    out->exists = 1;

    int fd = -1;
    int rc = mica_os_open_ro(path, &fd, err);
    mica_mfree(path);
    if (rc != MICA_OK) return rc;

    uint64_t size = 0;
    rc = mica_os_fsize(fd, &size, err);
    if (rc != MICA_OK) {
        mica_os_close(fd);
        return rc;
    }
    out->size_bytes = size;
    if (size < MICA_WAL_HDR_SIZE) {
        mica_os_close(fd);
        out->valid = 0;
        return MICA_OK;
    }
    uint8_t hdr[MICA_WAL_HDR_SIZE];
    rc = mica_os_pread(fd, hdr, sizeof(hdr), 0, err);
    if (rc != MICA_OK) {
        mica_os_close(fd);
        return rc;
    }
    if (wal_header_check(hdr, page_size, NULL, err) != MICA_OK) {
        mica_os_close(fd);
        out->valid = 0;
        return MICA_OK;
    }

    uint8_t *payload = (uint8_t *)mica_malloc(page_size);
    if (!payload) {
        mica_os_close(fd);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    }
    uint64_t off = MICA_WAL_HDR_SIZE;
    uint64_t txn_id = 0;
    int in_txn = 0;
    out->valid = 1;
    while (off + MICA_WAL_REC_HDR <= size) {
        uint8_t rh[MICA_WAL_REC_HDR];
        if (mica_os_pread(fd, rh, sizeof(rh), off, err) != MICA_OK) break;
        uint32_t type = mica_rd32(rh + 4);
        uint32_t plen = mica_rd32(rh + 8);
        if (mica_rd32(rh + 0) != MICA_WAL_REC_MAGIC) {
            out->valid = 0;
            break;
        }
        if (type == MICA_WAL_REC_PAGE && plen == page_size) {
            if (mica_os_pread(fd, payload, plen, off + MICA_WAL_REC_HDR, err) != MICA_OK)
                break;
        }
        uint32_t rtype, rlen;
        uint64_t rtxn, rpgno;
        if (record_header_check(rh, page_size, &rtype, &rlen, &rtxn, &rpgno, payload,
                                err) != MICA_OK) {
            out->valid = 0;
            break;
        }
        if (rtype == MICA_WAL_REC_PAGE) {
            if (!in_txn) {
                in_txn = 1;
                txn_id = rtxn;
            } else if (rtxn != txn_id) {
                out->valid = 0;
                break;
            }
            out->records++;
            off += MICA_WAL_REC_HDR + rlen;
        } else {
            if (!in_txn || rtxn != txn_id) {
                out->valid = 0;
                break;
            }
            out->records++;
            out->committed_txns++;
            in_txn = 0;
            off += MICA_WAL_REC_HDR;
        }
    }
    if (in_txn) out->valid = 0; /* an unterminated transaction is present */
    out->recovery_pending = out->committed_txns > 0;
    mica_mfree(payload);
    mica_os_close(fd);
    return MICA_OK;
}
