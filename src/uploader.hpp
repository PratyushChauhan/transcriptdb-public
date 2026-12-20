#pragma once
// A collector's sink (the Uploader class of src/collect.ts): buffers one source's redacted records and posts them to
// the server's /v1/ingest in zstd-compressed batches. The batch JSON is in "Wire formats" in docs/cpp-port.md.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "core/capture.hpp"
#include "core/common.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/store.hpp"

namespace tdb {

/** Where a collector uploads (collector.json, TS `CollectorConfig`). */
struct CollectorConfig {
  std::string server;  // base URL, e.g. "https://host:7745"
  std::string token;
};

/** A batch is sent once its records hold this many raw bytes (TS `BATCH_BYTES`). */
inline constexpr size_t kBatchBytes = size_t{8} << 20;

/** An upload or heartbeat ends after this many seconds in which no byte moves (Bun's fetch: about 300 s of silence). */
inline constexpr int kUploadIdleS = 300;

/** Hard limit in seconds on one upload or heartbeat (AGENTS.md rule 2); a slow one that keeps moving ends well inside. */
inline constexpr double kUploadMaxS = 3600;

/** Buffers one source's records and uploads them in ~8 MB batches. Must not outlive its Log. */
class Uploader {
 public:
  /**
   * Prepares the uploader for one source. The batch's `source` is `{path, kind, tables?, ignore?, adapter}`, as
   * collect.ts builds it from the adapter's source object.
   *
   * Args:
   *   cfg: Server URL and token.
   *   src: The source being captured.
   *   adapter: The adapter's name.
   *   log: Logger (`[collect] batch sent` debug lines).
   */
  Uploader(CollectorConfig cfg, const capture::Source& src, std::string_view adapter, Log& log);

  /**
   * Queues one record and sends a batch once kBatchBytes raw bytes are queued.
   *
   * Args:
   *   r: The record.
   *
   * Returns:
   *   Nothing, or the send error.
   */
  [[nodiscard]] Result<void> add(store::NewRecord r);

  /**
   * Sends the final batch, which commits the cursor on the server, if anything was captured or sent.
   *
   * Args:
   *   cursor: The cursor capture() returned.
   *
   * Returns:
   *   Nothing, or the send error.
   */
  [[nodiscard]] Result<void> finish(const json::Value& cursor);

  /** Returns: how many records the server acknowledged so far. */
  [[nodiscard]] int64_t sent() const { return sent_; }

 private:
  /**
   * Posts the queued records as one batch.
   *
   * Args:
   *   final: Whether this is the source's last batch.
   *   cursor: The cursor (final batch), or undefined (left out of the JSON).
   *
   * Returns:
   *   Nothing, or an error: transport, `server <status>: <first 300 characters>`, or a body that is not JSON.
   */
  [[nodiscard]] Result<void> send(bool final, const json::Value& cursor);

  CollectorConfig cfg_;
  std::string path_;
  std::string source_;   // the batch's `source` as JSON text
  Log& log_;
  std::string records_;  // the queued records as JSON, comma-separated
  int64_t count_ = 0;    // queued records
  size_t size_ = 0;      // their raw bytes
  int64_t sent_ = 0;
};

}  // namespace tdb
