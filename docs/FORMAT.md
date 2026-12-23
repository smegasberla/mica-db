# MicaDB on-disk format (version 1)

Everything is **little-endian**, on every host.  A database is a single file
of fixed size pages; a write-ahead log lives next to it and is only needed
while a handle is open or after a crash.

```
<database>.mica        the database
<database>.mica-wal    write-ahead log (physical page images)
<database>.mica-tmp    compaction scratch file (only while compacting)
```

## Pages

Page 0 is the database header.  Every other page belongs to a B+ tree, an
overflow chain or the free list.

### Page header (40 bytes, every page)

| offset | size | field |
|-------:|-----:|-------|
| 0  | 4 | CRC32 of bytes `[4, page_size)` |
| 4  | 2 | page type |
| 6  | 2 | flags (reserved, zero) |
| 8  | 4 | cell count, or payload bytes on an overflow page |
| 12 | 4 | offset of the first byte of cell content |
| 16 | 8 | page number of this page |
| 24 | 8 | right sibling / leftmost child / next overflow page / next free page |
| 32 | 8 | previous sibling (leaf pages) |

Page types: `0` free, `1` header, `2` internal B+ tree node, `3` leaf,
`4` overflow.

Cells are addressed through a slot array that starts right after the header
(`offset 40`), one 16-bit offset per cell, in key order.  Cell content grows
downwards from the end of the page, so a page is full when
`cell_content_start - (40 + 2 * cell_count)` is smaller than the cell plus
its slot.

### Database header (page 0, after the page header)

| offset | size | field |
|-------:|-----:|-------|
| 40  | 8 | magic `MICADB\x00\x1a` |
| 48  | 4 | format version (1) |
| 52  | 4 | page size in bytes |
| 56  | 8 | page count |
| 64  | 8 | head of the free list (0 = empty) |
| 72  | 8 | number of free pages |
| 80  | 8 | root page of the catalog tree |
| 88  | 8 | root page of the change log tree |
| 96  | 8 | sequence number of the newest change |
| 104 | 8 | number of retained change records |
| 112 | 8 | reserved |
| 120 | 8 | random database id |

The database id binds a write-ahead log to the file it belongs to: a log
recovered into a different (or replaced) database is discarded instead of
being replayed.

## B+ tree cells

Keys compare **bytewise**, shorter first on a tie, and a tree never contains
two equal keys.

* leaf cell: `key_len(4) value_len(4) key value`
* overflow marker: `key_len(4) 0xffffffff overflow_head(8) total_len(4) key`
  (the value lives in an overflow chain; `total_len` is its full length)
* internal cell: `key_len(4) child_page(8) key`

Leaf pages are doubly linked (`next`/`prev`) so a scan never has to
re-descend the tree.  Values larger than a page go to a chain of overflow
pages; the chain is released when the cell is replaced or deleted.

Removing a cell rewrites the page and packs the surviving cells, so a page
that is updated in place never fills up with dead bytes.

## Records

The value stored in a collection's primary tree is:

```
flags(1) [expire_at(8)] mica_doc_v1
```

`flags` bit 0 means "an absolute expiry follows" (milliseconds since the
epoch).  Expired records are invisible to reads and are removed by
`mica_expire()` and by compaction.

## MicaDoc v1

```
version(1) field_count(4) { field_name_len(4) field_name value }*
```

Values are self-describing: a one byte type tag followed by the payload.
Scalars: null, bool, int64, uint64, double, timestamp, string, binary.
Containers: array and object (object fields carry a length-prefixed name).
The decoder validates every length against the remaining input, rejects
unknown type tags, rejects duplicate field names, refuses nesting deeper
than 64 levels and rejects trailing bytes; a failed decode frees everything
it had allocated.

## Catalog

The catalog is a B+ tree keyed by collection name.  Each entry stores the
collection's primary root, TTL root, document count, TTL entry count,
default TTL, flags and the metadata of its secondary indexes (name, path,
uniqueness, root, entry count).

## Secondary index keys

An index entry key is

```
type_tag(1) canonical_value_encoding escaped_primary_key
```

`0x00` inside the primary key is escaped as `0x00 0xff`; strings and binary
values are terminated with `0x00 0x00`.  Numbers use an 11 byte encoding
that keeps the exact order of signed integers, unsigned integers, doubles
and timestamps, so a range scan over a mixed numeric field returns rows in
value order.  Index values are empty; everything needed is in the key.
Unique indexes skip documents whose indexed field is missing or null.

## TTL index

```
expiry_be(8) primary_key_len(4) primary_key
```

The expiry is big-endian so expiry order is byte order, which lets cleanup
stop at the first record that has not expired yet.

## Write-ahead log

Header (32 bytes): magic `MICAWAL\x00`, version, page size, database id,
header CRC, reserved.

Each record has a 32 byte header: record magic, record type, payload length,
payload CRC, transaction id, and either the page number (page image) or the
number of committed pages (commit record).

Recovery runs in two passes: the first validates every record and finds the
transactions that end with a commit record, the second replays their page
images in order, fsyncs the database and truncates the log.  A torn tail and
any transaction without a commit record are ignored.

## Backup

A backup is a self-contained file:

```
header(40)  magic "MICABKUP\0", version, page size, page count,
            database id, CRC of the first 32 bytes, reserved
pages       page_count * page_size bytes, in page order
footer(16)  magic "MICAEND\0", CRC of every page byte, reserved
```

`mica_restore()` validates the signature, version, sizes, header checksum
and trailing checksum, writes the database, runs a full integrity check on
it and removes the file again if that check fails.
