#pragma once
// The raw archive (port of src/core/store.ts): redacted source records packed into zstd chunks, deduplicated by
// (source file, key, SHA-256 of the bytes). Also the zstd helpers that the uploader and the server share.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "core/common.hpp"
#include "core/db.hpp"
#include "core/log.hpp"

namespace tdb::zstd {

/**
 * Compresses bytes into one zstd frame with the content size, like `Bun.zstdCompressSync(b, {level})`.
 *
 * Args:
 *   bytes: The data.
 *   level: Compression level (1-22; store chunks use 9, uploads 3).
 *
 * Returns:
 *   The frame, or an error.
 */
[[nodiscard]] Result<std::string> compress(std::string_view bytes, int level);

/**
 * Decompresses one or more concatenated zstd frames, like `Bun.zstdDecompressSync`. Frames without a content
 * size (streamed) are decoded in steps; checksums are verified. Empty input gives empty output. Memory follows the
 * bytes really decoded: a content size in a frame header is trusted only up to 64 times the input and 64 MiB.
 *
 * Args:
 *   bytes: The frames.
 *   max_size: Most output bytes allowed (AGENTS.md rule 3).
 *
 * Returns:
 *   The data, or an error (invalid, truncated or trailing data, or more than max_size bytes).
 */
[[nodiscard]] Result<std::string> decompress(std::string_view bytes, size_t max_size);

}  // namespace tdb::zstd

namespace tdb::store {

inline constexpr size_t kChunkTarget = size_t{4} << 20;  // ~4 MiB of raw records per zstd frame: catches cross-record repetition
inline constexpr int kZstdLevel = 9;
inline constexpr size_t kMaxChunkBytes = size_t{4} << 30;  // biggest chunk read_records decompresses (fsx::read_file's cap)

/** One redacted record to store. */
struct NewRecord {
  std::string key;  // stable id within the source file (byte offset, table:primary key, "file")
  int64_t seq = 0;  // source order
  std::string bytes;
  std::vector<Hit> hits;
};

/** One stored record, as read back. */
struct StoredRecord {
  int64_t id = 0;
  std::string key;
  int64_t seq = 0;
  std::string bytes;
};

/**
 * Buffers redacted records for one source file, skips ones already stored (same key and content hash) and packs the
 * rest into zstd chunks. Call inside a transaction; flush() before committing. Must not outlive its Db or Log.
 */
class RecordWriter {
 public:
  /**
   * Prepares the writer's statements.
   *
   * Args:
   *   db: The open archive.
   *   file_id: The source_files row the records belong to.
   *   log: Logger (debug line per chunk).
   *
   * Returns:
   *   The writer, or an error.
   */
  [[nodiscard]] static Result<RecordWriter> create(db::Db& db, int64_t file_id, Log& log);

  /**
   * Queues one record unless an identical (key, content) record already exists for this file. Flushes when the
   * queue reaches kChunkTarget bytes.
   *
   * Args:
   *   r: The record.
   *
   * Returns:
   *   Nothing, or an error.
   */
  [[nodiscard]] Result<void> add(NewRecord r);

  /**
   * Compresses the queued records into one chunk and inserts their index rows and redactions.
   *
   * Returns:
   *   Nothing, or an error.
   */
  [[nodiscard]] Result<void> flush();

  /** Returns: how many records were stored (counted when their chunk is written). */
  [[nodiscard]] int64_t added() const { return added_; }

  /** Returns: how many records were skipped as already stored. */
  [[nodiscard]] int64_t skipped() const { return skipped_; }

 private:
  struct Pending {
    NewRecord r;
    std::string sha;  // raw SHA-256 of r.bytes
  };

  /** Args: as in create(), plus its four prepared statements. */
  RecordWriter(db::Db& db, int64_t file_id, Log& log, db::Stmt exists, db::Stmt chunk, db::Stmt record, db::Stmt hit);

  db::Db& db_;
  Log& log_;
  int64_t file_id_;
  db::Stmt exists_;
  db::Stmt chunk_;
  db::Stmt record_;
  db::Stmt hit_;
  std::vector<Pending> pending_;
  size_t size_ = 0;
  std::unordered_set<std::string> seen_;  // key + '\0' + raw SHA-256
  int64_t added_ = 0;
  int64_t skipped_ = 0;
};

/**
 * Reads every stored record of a source file in source order (seq, then arrival), like `readRecords`. Keeps up to 8
 * decompressed chunks cached, since records of one file are mostly contiguous.
 *
 * Args:
 *   db: The open archive.
 *   file_id: The source_files row.
 *
 * Returns:
 *   The records, or an error (a missing or corrupt chunk, or a record outside its chunk).
 */
[[nodiscard]] Result<std::vector<StoredRecord>> read_records(db::Db& db, int64_t file_id);

/**
 * Keeps only the newest stored version of each key (rows updated in place at the source), like `latestByKey`: the
 * last record of each key wins, then all are sorted by seq, then id.
 *
 * Args:
 *   records: Records in read_records order.
 *
 * Returns:
 *   One record per key.
 */
[[nodiscard]] std::vector<StoredRecord> latest_by_key(std::vector<StoredRecord> records);

}  // namespace tdb::store
