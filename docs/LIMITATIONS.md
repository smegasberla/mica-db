# Limitations and performance characteristics

This file states plainly what MicaDB does **not** do, and what the measured
cost of what it does is.  Nothing here is aspirational.

## Not implemented

* **No compression.**  Values are stored as they are given.  Compression was
  considered and left out: the workloads in `benchmarks/` are dominated by
  per-commit page writes, not by value bytes, so a compression layer would
  cost CPU on every read and write without a measurable win on the
  benchmarks that ship with the engine.
* **No encryption.**  A database file is readable by anyone who can read it.
  Encrypting at rest would need a vetted algorithm and key management; a
  home-made cipher is not acceptable, so nothing is provided.
* **No hash indexes.**  Secondary indexes are ordered B+ trees.  They serve
  equality lookups in O(log n) and additionally support ranges and ordered
  scans, which a hash index cannot.
* **No MVCC snapshots for readers.**  Readers see the last committed state.
  They never see a partial transaction, and they are never blocked by a
  writer except for the duration of a single call, but a reader does not get
  a stable view across several calls.
* **No multi-process sharing.**  A handle takes an exclusive advisory lock;
  a second handle on the same file fails with `MICA_ERR_LOCKED`.  There is no
  client/server mode.
* **No joins, aggregations or server-side queries.**  The query API filters,
  sorts, projects and paginates a single collection.
* **No incremental backup.**  `mica_backup()` writes a full copy.
* **No per-collection change feed.**  The change feed is database wide; each
  record carries its collection name.
* **No index on arrays or objects.**  Writing a document whose indexed field
  holds an array or an object returns `MICA_ERR_NOT_INDEXABLE` (the write is
  refused, it is not silently skipped).

## Behaviour worth knowing

* **Unique indexes are sparse for missing and null fields.**  Any number of
  documents may omit the field; two documents may not share a non-null value.
* **The change feed retention is approximate.**  At least `changefeed_max`
  newest records are always readable; the log is trimmed in batches, so it
  may briefly hold up to ~12% more.  `mica_changes_set_max()` applies the new
  limit immediately.
* **TTL is lazy plus explicit.**  Expired records are invisible to every read
  and are skipped by scans, exports and compaction; they are physically
  removed by `mica_expire()`, by the automatic cleanup that runs on writes
  (bounded per call) and by compaction.
* **Compaction needs room for a second copy** of the database and requires
  that no transaction is open.  It rewrites the file atomically.
* **JSON import reads the whole file into memory.**  It is an interchange
  path, not a bulk loader for files larger than RAM; the database itself
  never needs to fit in memory.
* **Sorting materialises results** unless the sort field is indexed and the
  scan already produces that order.  With a `limit`/`offset` small enough to
  matter, a bounded top-N heap is used instead of a full sort.
* **Automatic checkpointing** happens when the log passes
  `auto_checkpoint_bytes` (4 MiB by default).  A checkpoint fsyncs the main
  file and truncates the log, so it is a latency spike, not a pause.

## Limits

| limit | value |
|-------|-------|
| page size | 512 .. 65536 bytes, power of two |
| key | `page_size / 4 - 32` bytes |
| value | 1 GiB |
| document nesting | 64 levels |
| B+ tree depth | 24 levels |
| collection / index name | 128 bytes |
| field name | 1024 bytes |

## Measured performance

Numbers below come from `mica_bench` on the machine described in
`README.md` (4 KiB pages, 4 MiB page cache, full durability unless noted).
They are a snapshot of one machine, not a guarantee.

See the table in `README.md`; the shape of the result is:

* a single-record write costs one commit: the pages it dirties (primary
  leaf, catalog leaf, header and, with the change feed, the change-log leaf)
  are written to the log as whole page images and fsynced;
* batching writes into one transaction (`mica_put_many`, or an explicit
  transaction) amortises that cost and is one to two orders of magnitude
  faster per record;
* point reads and scans are served from the page cache and are far cheaper
  than writes;
* an indexed query is roughly two orders of magnitude faster than the same
  query without an index on a 50 000 record collection.

## Durability

`MICA_DURABILITY_FULL` (the default) fsyncs the log on every commit, so a
committed transaction survives a process crash and a power loss.
`MICA_DURABILITY_NORMAL` fsyncs only before pages reach the main file: a
power loss can lose the most recent commits, but the database stays
internally consistent.  `MICA_DURABILITY_OFF` never fsyncs: a process crash
is safe, a power loss is not.

The engine has been tested with injected write failures and with a process
killed in the middle of a log write; in both cases the committed data is
intact and the integrity check passes.
