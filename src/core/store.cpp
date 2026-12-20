#include "core/store.hpp"

#include <zstd.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <format>
#include <memory>
#include <source_location>
#include <unordered_map>
#include <utility>

#include "core/crypto.hpp"

namespace tdb {
namespace {

/** Names a failed invariant check with its source line (AGENTS.md rule 5). */
Error broken(std::string_view what, std::source_location loc = std::source_location::current()) {
  return Error{std::format("{}:{}: {}", loc.file_name(), loc.line(), what)};
}

/** zstd::decompress's first output buffer is at most this many times the input (a real archive's chunks: 8.6x on
 *  average, 2 of 3,612 above 64x) and at most kMaxFirstOut bytes. */
constexpr size_t kFirstOutRatio = 64;
constexpr size_t kMaxFirstOut = size_t{64} << 20;

/** Frees a zstd decompression stream. */
struct DStreamFree {
  void operator()(ZSTD_DStream* d) const noexcept { static_cast<void>(ZSTD_freeDStream(d)); }  // 0 for a created stream
};

/** Milliseconds since the epoch, like Date.now(). */
int64_t now_ms() {
  using std::chrono::duration_cast;
  return duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

}  // namespace

namespace zstd {

Result<std::string> compress(std::string_view bytes, int level) {
  const size_t bound = ZSTD_compressBound(bytes.size());
  if (ZSTD_isError(bound)) return fail(std::format("zstd: {} bytes is too much to compress", bytes.size()));
  std::string out;
  size_t n = 0;
  out.resize_and_overwrite(bound, [&](char* p, size_t cap) {
    n = ZSTD_compress(p, cap, bytes.data(), bytes.size(), level);
    return ZSTD_isError(n) ? 0 : n;
  });
  if (ZSTD_isError(n)) return fail(std::format("zstd: compress failed: {}", ZSTD_getErrorName(n)));
  return out;
}

Result<std::string> decompress(std::string_view bytes, size_t max_size) {
  if (bytes.empty()) return std::string();  // Bun returns an empty buffer
  const std::unique_ptr<ZSTD_DStream, DStreamFree> ds(ZSTD_createDStream());
  if (!ds) return fail("zstd: out of memory");
  // Size the output for the first frame when it records its size: zstd then decodes that frame in one pass. A header
  // can claim any size, so trust it only up to 64 times the input and 64 MiB; past that the buffer doubles as zstd
  // fills it, so memory follows the data really decoded.
  const unsigned long long first = ZSTD_getFrameContentSize(bytes.data(), bytes.size());
  const bool known = first != ZSTD_CONTENTSIZE_UNKNOWN && first != ZSTD_CONTENTSIZE_ERROR;
  const unsigned long long guess = known ? first : std::max(ZSTD_DStreamOutSize(), bytes.size() * 4);
  const size_t trusted = std::clamp(bytes.size() * kFirstOutRatio, ZSTD_DStreamOutSize(), kMaxFirstOut);
  std::string out(static_cast<size_t>(std::min<unsigned long long>({max_size, guess, trusted})), '\0');
  ZSTD_inBuffer in{bytes.data(), bytes.size(), 0};
  size_t produced = 0;
  // Each call ends a frame, uses up the input or fills the output (which then doubles), so this bound is generous.
  const size_t rounds = bytes.size() + 128;
  for (size_t round = 0; round < rounds; ++round) {
    ZSTD_outBuffer o{out.data(), out.size(), produced};
    const size_t left = ZSTD_decompressStream(ds.get(), &o, &in);
    if (ZSTD_isError(left)) return fail(std::format("zstd: decompress failed: {}", ZSTD_getErrorName(left)));
    produced = o.pos;
    if (in.pos == in.size && left == 0) {
      out.resize(produced);
      return out;
    }
    if (produced < out.size()) {
      if (in.pos == in.size) return fail("zstd: decompress failed: truncated frame");
      continue;  // a frame ended and another follows
    }
    if (out.size() >= max_size) return fail(std::format("zstd: decompressed data is over {} bytes", max_size));
    out.resize(std::min(max_size, std::max(out.size() * 2, ZSTD_DStreamOutSize())));
  }
  return std::unexpected(broken("zstd: decompression made no progress"));
}

}  // namespace zstd

namespace store {
namespace {

/** Up to 8 decompressed chunks; the oldest is dropped first, like the Map in readRecords. */
class ChunkCache {
 public:
  explicit ChunkCache(db::Stmt select) : select_(std::move(select)) {}

  /** Returns the chunk's bytes (valid until the next get), loading and decompressing them when they are not cached. */
  Result<std::string_view> get(int64_t chunk_id) {
    for (const auto& [id, bytes] : chunks_) {
      if (id == chunk_id) return bytes;
    }
    if (auto ok = select_.bind_all(chunk_id); !ok) return std::unexpected(ok.error());
    auto row = select_.step();
    if (!row) return std::unexpected(row.error());
    if (!*row) return fail(std::format("store: chunk {} is missing", chunk_id));
    auto bytes = zstd::decompress(select_.col_blob(0), kMaxChunkBytes);
    select_.reset();
    if (!bytes) return fail(std::format("store: chunk {}: {}", chunk_id, bytes.error().message));
    if (chunks_.size() >= 8) chunks_.pop_front();
    chunks_.emplace_back(chunk_id, std::move(*bytes));
    return chunks_.back().second;
  }

 private:
  db::Stmt select_;
  std::deque<std::pair<int64_t, std::string>> chunks_;
};

}  // namespace

RecordWriter::RecordWriter(db::Db& db, int64_t file_id, Log& log, db::Stmt exists, db::Stmt chunk, db::Stmt record,
                           db::Stmt hit)
    : db_(db),
      log_(log),
      file_id_(file_id),
      exists_(std::move(exists)),
      chunk_(std::move(chunk)),
      record_(std::move(record)),
      hit_(std::move(hit)) {}

Result<RecordWriter> RecordWriter::create(db::Db& db, int64_t file_id, Log& log) {
  auto exists = db.prepare("select 1 from records where source_file_id = ? and key = ? and sha256 = ?");
  auto chunk = db.prepare("insert into chunks (data, raw_size, n) values (?, ?, ?)");
  auto record = db.prepare(
      "insert into records (source_file_id, key, seq, sha256, chunk_id, off, len, observed_at, redaction_version)\n"
      "       values (?, ?, ?, ?, ?, ?, ?, ?, ?)");
  auto hit = db.prepare("insert into redactions (record_id, rule, tag) values (?, ?, ?)");
  for (const auto* st : {&exists, &chunk, &record, &hit}) {
    if (!*st) return std::unexpected(st->error());
  }
  return RecordWriter(db, file_id, log, std::move(*exists), std::move(*chunk), std::move(*record), std::move(*hit));
}

Result<void> RecordWriter::add(NewRecord r) {
  std::string sha = crypto::sha256(r.bytes);
  std::string id = r.key + '\0' + sha;
  if (seen_.contains(id)) {
    ++skipped_;
    return {};
  }
  if (auto ok = exists_.bind_all(file_id_, r.key, db::BlobRef{sha}); !ok) return ok;
  auto found = exists_.step();
  exists_.reset();  // ends the read, so the statement holds no snapshot between calls
  if (!found) return std::unexpected(found.error());
  if (*found) {
    ++skipped_;
    return {};
  }
  seen_.insert(std::move(id));
  size_ += r.bytes.size();
  pending_.push_back({std::move(r), std::move(sha)});
  if (size_ >= kChunkTarget) return flush();
  return {};
}

Result<void> RecordWriter::flush() {
  if (pending_.empty()) return {};
  std::string raw;
  raw.reserve(size_);
  for (const auto& p : pending_) raw += p.r.bytes;
  auto data = zstd::compress(raw, kZstdLevel);
  if (!data) return std::unexpected(data.error());
  if (auto ok = chunk_.bind_all(db::BlobRef{*data}, raw.size(), pending_.size()); !ok) return ok;
  if (auto ok = chunk_.run(); !ok) return ok;
  const int64_t chunk_id = db_.last_insert_rowid();
  const int64_t now = now_ms();
  size_t off = 0;
  for (const auto& p : pending_) {
    const auto& r = p.r;
    auto ok = record_.bind_all(file_id_, r.key, r.seq, db::BlobRef{p.sha}, chunk_id, off, r.bytes.size(), now, kRedactionVersion);
    if (ok) ok = record_.run();
    if (!ok) return std::unexpected(Error{std::format("store: record '{}': {}", r.key, ok.error().message)});
    const int64_t id = db_.last_insert_rowid();
    for (const auto& h : r.hits) {
      if (auto ins = hit_.bind_all(id, h.rule, h.tag); !ins) return ins;
      if (auto ins = hit_.run(); !ins) return ins;
    }
    off += r.bytes.size();
  }
  log_.debug("store", "chunk written",
             json::object({{"chunkId", chunk_id}, {"records", pending_.size()}, {"raw", raw.size()}, {"stored", data->size()}}));
  added_ += static_cast<int64_t>(pending_.size());
  pending_.clear();
  size_ = 0;
  return {};
}

Result<std::vector<StoredRecord>> read_records(db::Db& db, int64_t file_id) {
  auto rows = db.prepare("select id, key, seq, chunk_id, off, len from records where source_file_id = ? order by seq, id");
  if (!rows) return std::unexpected(rows.error());
  auto select = db.prepare("select data from chunks where id = ?");
  if (!select) return std::unexpected(select.error());
  if (auto ok = rows->bind_all(file_id); !ok) return std::unexpected(ok.error());
  ChunkCache cache(std::move(*select));
  std::vector<StoredRecord> out;
  for (uint64_t n = 0; n < db::kMaxSteps; ++n) {
    auto more = rows->step();
    if (!more) return std::unexpected(more.error());
    if (!*more) return out;
    auto chunk = cache.get(rows->col_int(3));
    if (!chunk) return std::unexpected(chunk.error());
    const std::string_view buf = *chunk;
    const int64_t off = rows->col_int(4);
    const int64_t len = rows->col_int(5);
    // readRecords' subarray would silently cut a record that runs past its chunk; that means a corrupt archive.
    if (off < 0 || len < 0 || static_cast<uint64_t>(off) + static_cast<uint64_t>(len) > buf.size())
      return fail(std::format("store: record {} (off {}, len {}) is outside its {}-byte chunk", rows->col_int(0), off, len, buf.size()));
    out.push_back({rows->col_int(0), rows->col_text(1), rows->col_int(2),
                   std::string(buf.substr(static_cast<size_t>(off), static_cast<size_t>(len)))});
  }
  return std::unexpected(broken(std::format("store: file {} has more than {} records", file_id, db::kMaxSteps)));
}

std::vector<StoredRecord> latest_by_key(std::vector<StoredRecord> records) {
  // new Map(records.map(r => [r.key, r])): a key keeps the place of its first record and the value of its last.
  std::vector<StoredRecord> out;
  std::unordered_map<std::string, size_t> where;
  for (auto& r : records) {
    const auto [it, fresh] = where.try_emplace(r.key, out.size());
    if (fresh) {
      out.push_back(std::move(r));
    } else {
      out[it->second] = std::move(r);
    }
  }
  std::ranges::stable_sort(out, [](const StoredRecord& a, const StoredRecord& b) {
    return a.seq != b.seq ? a.seq < b.seq : a.id < b.id;
  });
  return out;
}

}  // namespace store
}  // namespace tdb
