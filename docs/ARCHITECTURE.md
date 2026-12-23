# MicaDB architecture

MicaDB is an embedded, file based, schema-less document store.  It is a
library: a process opens a file, calls functions, and closes it again.  There
is no server, no SQL and no third party dependency.

```
                      public API (include/mica.h)
                                 |
   values/documents (mica_value.c, mica_codec.c, mica_json.c)
                                 |
   collections + CRUD + transactions + TTL + change feed (mica_db.c)
        |                |                     |
   query engine     catalog overlay      maintenance
   (mica_query.c)   (mica_catalog.c)    (compact, backup, integrity)
        |                |                     |
   B+ trees (mica_btree.c) ---- pager (mica_pager.c) ---- WAL (mica_wal.c)
                                 |
                     platform layer (mica_platform.c)
```

## Storage engine

**Pager.** Owns the file, the page cache and the free list.  Committed pages
are immutable; a transaction that needs to modify a page gets a private
copy-on-write version in a *working set* that lives beside the cache.  The
cache is a bounded LRU over committed pages (4 MiB by default, lazily
filled, trimmed after large commits) - the database is never loaded into
memory.  Free pages form an intrusive linked list through the page header,
so allocation is O(1) and space is reused before the file grows.

**B+ trees.** Every collection has a primary tree keyed by the (binary safe)
primary key, plus one tree per secondary index and one for its TTL entries.
Variable length cells, overflow chains for large values, leaf pages linked
in both directions for scans, recursive insert with split propagation,
deletion that frees empty subtrees, and a structural verifier used by the
integrity checker.  Removing a cell repacks the page.

**WAL.** Whole page images of the pages a transaction dirtied, followed by a
commit record.  The log is the source of truth after a crash: recovery
replays only transactions that have a commit record, then truncates the log.
Durability modes: `FULL` (fsync per commit, the default), `NORMAL` (fsync
before pages reach the main file), `OFF` (never fsync).

**Catalog.** A B+ tree keyed by collection name, plus two in-memory hash
tables: the committed catalog and a transaction-local overlay.  CRUD never
touches the catalog tree; only the commit writes the overlay's dirty entries
back.

## Transactions and concurrency

One writer, many readers, in one process:

* A write runs either implicitly (one transaction per API call) or
  explicitly (`mica_txn_begin` / `mica_txn_commit` / `mica_txn_rollback`).
* A transaction sees its own uncommitted writes.  Readers see the last
  committed state and never a partial transaction, because uncommitted pages
  only exist in the writer's working set.
* Readers are never blocked by a writer and a writer is never blocked by
  readers except for the duration of a single call (a reader/writer lock
  guards the handle).
* A second writer (another thread or another handle) gets `MICA_ERR_BUSY`.
  A second *handle on the same file* gets `MICA_ERR_LOCKED` (advisory file
  lock), so two processes never write the same database.

Isolation is therefore **read committed with atomic writes**: no dirty reads,
no lost updates inside a transaction, and no reader ever observes a
half-applied change.  There is no MVCC snapshot for readers - a long running
reader blocks a writer only while a call is in flight.

## Query engine

A query is a filter tree plus sort / limit / offset / projection.  The
planner collects the top level AND conjuncts, looks for an equality or range
restriction on an indexed field, and chooses between

* an **index scan** (seek to the range, walk the index in key order),
* a **primary scan** (walk the primary tree in key order), and
* a **range scan** on the primary key.

Sorting uses the index order when the sort field is indexed and the scan
already produces that order; otherwise results are materialised and sorted,
with a bounded top-N heap when limit + offset is small.  Residual conditions
that the index cannot evaluate are applied to each candidate document.
Cursors reposition themselves after committed changes, so iterating while
another thread writes never reads a stale page.

## Maintenance

* **TTL** - an ordered index of expiry times; `mica_expire()` walks it and
  stops at the first record that is still alive, so cleanup costs time
  proportional to the number of expired records.
* **Compaction** - streams every live record into a fresh, densely packed
  file (dropping expired records and dead space), fsyncs it and renames it
  over the old one; the handle is swapped onto the new file.
* **Backup / restore** - a checksummed full copy taken after a checkpoint
  under the writer lock; restore validates it and runs a full integrity
  check before handing the database back.
* **Integrity check** - read only; verifies page checksums and headers, the
  free list, every tree's structure and ordering, leaf chains, record
  decoding, index/record agreement, TTL agreement and page ownership, and
  reports leaked pages.  It never repairs anything.
* **Change feed** - an ordered tree of committed changes with a bounded
  retention; it is written inside the same transaction as the data change.

## Memory and safety

The library tracks its own allocations (a header per block) so
`mica_memory_usage()` reports the real footprint, and every allocation path
is leak checked under ASan in the test suite.  Nothing read from disk is
trusted: page checksums, bounds checks on every offset and length, depth
limits, and validation of every reference before it is followed.
