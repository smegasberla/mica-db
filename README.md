<p align="center">
  <img src="logo.svg" alt="MicaDB logo" width="180">
</p>

<h1 align="center">MicaDB</h1>

<p align="center">
  An embedded, file based, schema-less document database written from scratch in C11.
</p>

> **Made by AI.** MicaDB - the design, the engine, the tests, the benchmarks,
> the documentation and the logo - was written by an AI agent (Claude, an
> Anthropic model). Every statement in this README was checked by running the
> code: `make test`, `make sanitize` and `make check-both` pass, and the
> performance table below is the output of `make bench` on the machine
> described there.

MicaDB is an embedded, file based, schema-less document database written from
scratch in C11.  It is a library (`libmica`), not a server: a process opens a
`.mica` file, calls functions, and closes it again.  There is no SQL, no
third party dependency and no code borrowed from another database engine -
the pager, the B+ trees, the write-ahead log, the document codec, the JSON
parser and the query planner are all in this repository.

```c
#include "mica.h"

mica_config cfg;
mica_config_default(&cfg);              /* 4 KiB pages, 4 MiB cache, fsync per commit */
mica_db *db = NULL;
mica_open("app.mica", &cfg, &db, NULL);

mica_collection_create(db, "users", NULL);

mica_doc *d = mica_doc_new();
mica_value v = mica_value_string("Alice");
mica_doc_set(d, "name", &v);
mica_value_free(&v);
v = mica_value_int(30);
mica_doc_set(d, "age", &v);
mica_value_free(&v);
mica_put(db, "users", "alice", 5, d, NULL);
mica_doc_free(d);

mica_doc *got = NULL;
mica_get(db, "users", "alice", 5, &got, NULL);
mica_doc_free(got);
mica_close(db, NULL);
```

## What it does

* **Documents** - schema-less, nested, typed: null, boolean, int64, uint64,
  double, timestamp, string, binary, array, object.  Stored in a compact
  versioned binary format (MicaDoc v1), not as JSON.
* **Keys** - binary safe, any bytes, including the empty key.
* **Collections** - create, drop, list, inspect; several per database.
* **CRUD** - insert, get, update, delete, upsert, exists, count, raw record
  access, batch (`put_many`, `get_many`, `delete_many`, `upsert_many`) and
  cursor iteration.
* **Storage engine** - fixed size pages (512 .. 65536 bytes), free list,
  persistent B+ trees, overflow chains for large values, page checksums,
  a bounded LRU page cache (4 MiB by default) and space reclamation.
* **Transactions** - begin / commit / rollback, atomic writes, one writer and
  many readers, committed state visible to readers, no dirty reads.
* **Write-ahead log** - physical page images with commit records, two pass
  crash recovery, incomplete transactions rejected, checkpointing,
  truncation, three durability modes.
* **Indexes** - ordered secondary indexes, unique or not, on dotted paths;
  equality and range lookups; maintained automatically on every write.
* **Queries** - a C condition tree (`=`, `!=`, `<`, `<=`, `>`, `>=`,
  `exists`, `AND`, `OR`, `NOT`) with sorting, limit, offset, projection,
  index assisted execution and cursors.
* **TTL** - per record or per collection expiry with an ordered expiry index.
* **Maintenance** - compaction, backup and restore, read-only integrity
  check, change feed, statistics and diagnostics.
* **JSON** - an internal parser and serialiser plus collection import and
  export (JSON Lines and JSON arrays).

## Build, test, benchmark

Requirements: a C11 compiler (gcc or clang), make, POSIX (`pread`,
`pwrite`, `fsync`, `flock`, `pthread`).  Nothing else.

```sh
make                 # release: libmica.a, libmica.so and the mica CLI
make debug           # -O0 -g3 build
make static          # build/release/libmica.a only
make shared          # build/release/libmica.so only
make cli             # build/release/mica
make test            # build and run the test suite (62 tests)
make sanitize        # the same suite under ASan + UBSan with leak checking
make bench           # build and run the benchmarks
make example         # build and run the guided example
make check-both      # clean build + tests with gcc and with clang
make install         # PREFIX=/usr/local by default
make clean
```

The library builds with `-Wall -Wextra -Wpedantic -Wshadow
-Wstrict-prototypes -Wmissing-prototypes -Wpointer-arith -Wwrite-strings
-Wformat=2 -Wredundant-decls -Wvla` and no warnings.

## Install

MicaDB is built from source, so a C11 compiler and `make` are required.

**Linux, macOS and the BSDs**

```sh
curl -fsSL https://raw.githubusercontent.com/smegasberla/mica-db/master/scripts/install.sh | sh
```

**Windows (PowerShell)**

MicaDB is a POSIX library - it uses pthreads, `pread`/`pwrite`, `flock` and
`/dev/urandom` - so there is no native Windows build.  The Windows installer
builds and installs it inside WSL, which is where you compile and run the
programs that use it.

```powershell
irm https://raw.githubusercontent.com/smegasberla/mica-db/master/scripts/install.ps1 | iex
```

Uninstall with the matching command:

```sh
curl -fsSL https://raw.githubusercontent.com/smegasberla/mica-db/master/scripts/uninstall.sh | sh
```

```powershell
irm https://raw.githubusercontent.com/smegasberla/mica-db/master/scripts/uninstall.ps1 | iex
```

Both installers accept options; download the script first to pass them:

```sh
curl -fsSL https://raw.githubusercontent.com/smegasberla/mica-db/master/scripts/install.sh -o install.sh
sh install.sh --prefix "$HOME/.local" --ref master
```

```powershell
irm https://raw.githubusercontent.com/smegasberla/mica-db/master/scripts/install.ps1 -OutFile install.ps1
.\install.ps1 -Prefix '$HOME/.local' -Distro Ubuntu
```

| option | POSIX | PowerShell | meaning |
|---|---|---|---|
| prefix | `--prefix DIR` / `PREFIX` | `-Prefix` | install into `DIR` (default `/usr/local`, or `$HOME/.local` when that is not writable) |
| ref | `--ref REF` / `MICA_REF` | `-Ref` | branch or tag to download (default `master`) |
| source | `--source DIR` / `MICA_SRC` | - | install from an existing checkout instead of downloading |
| distro | - | `-Distro` | which WSL distribution to install into |
| keep | `--keep` / `MICA_KEEP_SRC=1` | `-Keep` | keep the downloaded sources |

The installer builds the sources it finds (or downloads `master`), installs
`libmica.a`, `libmica.so` (`.dylib` on macOS), `mica.h` and the `mica` tool
into the prefix, and verifies the result by running `mica version`.  From a
checkout the same thing is `make && sudo make install`, and `sudo make
uninstall` removes it again.

## Command line tool

```
mica create <db>                        create an empty database
mica info <db>                          header and size information
mica stats <db>                         engine statistics
mica collections <db>                   list collections
mica mkcoll <db> <collection>           create a collection
mica dropcoll <db> <collection>         drop a collection and its data
mica collstat <db> <collection>         one collection in detail
mica count <db> <collection>            number of live records
mica ttl <db> <collection> <ms>         set the collection default TTL
mica expire <db>                        delete expired records
mica indexes <db> <collection>          list indexes
mica mkindex <db> <collection> <name> <path> [unique]
mica dropindex <db> <collection> <name>
mica check <db>                         full integrity check
mica walinfo <db>                       write-ahead log state
mica compact <db>                       rewrite the database compactly
mica backup <db> <file>                 consistent backup
mica restore <backup> <db>              restore into a new file
mica get <db> <collection> <key>        print one record as JSON
mica put <db> <collection> <key> <json> insert or replace a record
mica del <db> <collection> <key>        delete a record
mica dump <db> <collection> [limit]     print records as JSON lines
mica export <db> <collection> <file>    export to JSON lines
mica import <db> <collection> <file>    import JSON lines or an array
mica version
```

## Documentation

* [`docs/FORMAT.md`](docs/FORMAT.md) - the on-disk format, byte by byte.
* [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) - how the engine works.
* [`docs/API.md`](docs/API.md) - the public API, ownership rules, error codes.
* [`docs/LIMITATIONS.md`](docs/LIMITATIONS.md) - what is not implemented and
  what the measured costs are.

## Measured performance

`make bench` runs eleven workloads and prints throughput, mean / median / p99
latency, the database size, the library heap and the page cache size.

Measured on an Intel Core i7-12700H (20 threads), 31 GiB RAM, Linux
7.3.9-arch1-1, gcc 16.2.1 `-O2`, 4 KiB pages, 4 MiB page cache, full
durability, 50 000 operations per workload.  **The scratch directory was on
`/tmp`, which is a tmpfs on this machine**, so `fsync` is nearly free here;
on a real disk the write rows will be slower and the read rows unchanged.

| workload | ops | ops/sec | avg µs | p50 µs | p99 µs | database |
|---|---:|---:|---:|---:|---:|---:|
| insert (one txn per record) | 50 000 | 25 772 | 38.8 | 34.0 | 126.9 | 5.9 MB |
| batch (1000 records per txn) | 50 000 | 297 277 | 3.4 | 2 441 per batch | 3 738 | 6.1 MB |
| random get | 50 000 | 483 817 | 2.1 | 0.9 | 7.2 | 5.9 MB |
| sequential scan | 50 000 | 1 310 669 | 0.8 | 0.5 | 4.2 | 5.9 MB |
| random update | 50 000 | 18 950 | 52.8 | 42.8 | 145.3 | 11.7 MB |
| delete | 50 000 | 24 583 | 40.7 | 36.2 | 122.8 | 5.9 MB |
| mixed (50% read, 40% write, 10% insert) | 50 000 | 42 503 | 23.5 | 30.2 | 68.4 | 10.8 MB |
| indexed query (equality + equality) | 500 | 7 732 | 129.3 | 109.1 | 349.4 | 10.7 MB |
| same query without an index | 500 | 46 | 21 717 | 21 988 | 25 148 | 5.9 MB |
| 64 KiB documents | 500 | 2 773 | 360.7 | 206.7 | 3 647.6 | 69.5 MB |
| reopen (50 000 records) | 50 | 163 | 6 118 | 5 749 | 9 026 | 5.9 MB |

Memory: the library heap stayed at **4.2 MB** during every workload, of which
4.0 MB is the configured page cache - the cache never exceeded its bound, and
the database is never loaded into memory.

What the numbers say:

* a single record write costs one commit, and a commit writes the pages it
  dirtied (primary leaf, catalog leaf, header and, when the change feed is
  on, the change-log leaf) as whole page images;
* batching removes that cost almost entirely: 297 277 records/s in batches of
  1000 versus 25 772 single-record inserts/s;
* reads are served from the page cache: 484 000 point lookups/s and
  1.3 million scanned documents/s;
* an index is worth about 168x on this query (7 732/s versus 46/s).

Without the change feed a single-record insert is about twice as fast
(about 51 000 ops/s, measured with `mica_bench insert 20000 4096 4096 2`);
`mica_put_many` or an explicit transaction is the recommended way to load
data.

## Limitations

No compression, no encryption, no hash indexes, no MVCC snapshots, no
multi-process sharing, no joins or aggregations, no incremental backup, and
the change feed is database wide.  The full list, with the reasoning, is in
[`docs/LIMITATIONS.md`](docs/LIMITATIONS.md).

## Repository layout

```
include/mica.h            public API
src/platform/             allocation, buffers, files, CRC32, fault injection
src/document/             values, native codec, JSON parser/serialiser
src/storage/              pager, WAL, B+ tree, compaction
src/collection/           catalog
src/core/                 database, CRUD, transactions, TTL, change feed
src/query/                conditions, planner, cursors
src/diagnostics/          integrity checker
src/backup/               backup and restore
src/cli/                  the mica tool
tests/                    62 tests, including crash and I/O fault injection
scripts/                  install.sh, uninstall.sh, install.ps1, uninstall.ps1
benchmarks/               mica_bench
examples/                 a 15 step guided tour
docs/                     format, architecture, API, limitations
```

## About

MicaDB was written by an AI agent (Claude, an Anthropic model) working in a
terminal session: the architecture, the C sources, the test suite, the
benchmark program, the CLI, the documentation and the logo in this repository.
It was not reviewed by a human before publication; the automated checks it
ships with (`make test`, `make sanitize`, `make check-both`, `make bench`,
`make example`) are what verifies it.

## License

MIT - see [`LICENSE`](LICENSE).
