// Port of the Uploader class in src/collect.ts. See uploader.hpp.
#include "uploader.hpp"

#include <algorithm>
#include <format>
#include <span>
#include <string>
#include <utility>

#include "core/fsx.hpp"
#include "core/http.hpp"
#include "core/text.hpp"

namespace tdb {
namespace {

/** Returns: the batch's `source` as JSON, `{...source, adapter}` in the adapters' key order (path, kind, tables?,
 * ignore?). */
std::string source_json(const capture::Source& src, std::string_view adapter) {
  json::Object o;
  o.emplace_back("path", src.path);
  o.emplace_back("kind", capture::kind_name(src.kind));
  if (src.tables) o.emplace_back("tables", json::Array(src.tables->begin(), src.tables->end()));
  if (!src.ignore.empty()) {
    json::Object ignore;
    for (const auto& [table, cols] : src.ignore) json::set(ignore, table, json::Array(cols.begin(), cols.end()));
    o.emplace_back("ignore", std::move(ignore));
  }
  o.emplace_back("adapter", adapter);
  return json::stringify(json::Value(std::move(o))).value_or("{}");  // an object always serializes
}

/** Returns: the first `n` UTF-16 code units of a string, like `s.slice(0, n)`. */
std::string slice_units(std::string_view s, size_t n) {
  const text::U16 u = text::to_u16(s);
  return text::from_u16(std::span(u).first(std::min(n, u.size())));
}

}  // namespace

Uploader::Uploader(CollectorConfig cfg, const capture::Source& src, std::string_view adapter, Log& log)
    : cfg_(std::move(cfg)), path_(src.path), source_(source_json(src, adapter)), log_(log) {}

Result<void> Uploader::add(store::NewRecord r) {
  // One `{key, seq, data, hits}` item of the batch's records, serialized now so the batch is not held twice.
  records_ += count_ == 0 ? "{\"key\":" : ",{\"key\":";
  records_ += json::quote(r.key);
  records_ += ",\"seq\":" + text::js_number(static_cast<double>(r.seq));
  records_ += ",\"data\":\"" + text::base64_encode(r.bytes) + "\",\"hits\":[";
  for (size_t i = 0; i < r.hits.size(); ++i) {
    records_ += std::format("{}{{\"rule\":{},\"tag\":{}}}", i == 0 ? "" : ",", json::quote(r.hits[i].rule),
                            json::quote(r.hits[i].tag));
  }
  records_ += "]}";
  ++count_;
  size_ += r.bytes.size();
  if (size_ >= kBatchBytes) return send(false, json::Value());
  return {};
}

Result<void> Uploader::finish(const json::Value& cursor) {
  if (sent_ == 0 && count_ == 0) return {};
  return send(true, cursor);
}

Result<void> Uploader::send(bool final, const json::Value& cursor) {
  std::string batch = "{\"os\":" + json::quote(fsx::platform()) + ",\"source\":" + source_ + ",\"records\":[" + records_ + "]";
  if (const auto c = json::stringify(cursor)) batch += ",\"cursor\":" + *c;  // undefined is left out, as in JSON
  batch += final ? ",\"final\":true}" : ",\"final\":false}";
  const auto body = zstd::compress(batch, 3);
  if (!body) return std::unexpected(body.error());
  const auto url = http::url_join(cfg_.server, "/v1/ingest");
  if (!url) return std::unexpected(url.error());
  const http::Headers headers{
      {"authorization", "Bearer " + cfg_.token}, {"content-type", "application/json"}, {"x-tdb-encoding", "zstd"}};
  const auto res = http::request("POST", *url, headers, *body, kUploadMaxS, kUploadIdleS);
  if (!res) return std::unexpected(res.error());
  // Response.text() and .json() decode UTF-8 and drop a BOM.
  const std::string text = text::decode_utf8(res->body, true);
  if (res->status < 200 || res->status > 299) return fail(std::format("server {}: {}", res->status, slice_units(text, 300)));
  const auto out = json::parse(text);
  if (!out) return std::unexpected(out.error());
  json::Object data = json::object({{"path", path_}, {"records", count_}, {"bytes", body->size()}, {"final", final}}).obj();
  for (const auto& [k, v] : out->obj()) json::set(data, k, v);  // ...out
  log_.debug("collect", "batch sent", json::Value(std::move(data)));
  sent_ += count_;
  records_.clear();
  count_ = 0;
  size_ = 0;
  return {};
}

}  // namespace tdb
