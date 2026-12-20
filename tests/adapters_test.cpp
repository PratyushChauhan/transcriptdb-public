// Golden values come from Bun 1.4.4 running the adapters and normalize.ts of the last TS commit (TZ=UTC): the case
// table is Bun's archive rows for the same records, the other values are what Bun printed. See "Normalize" in
// docs/cpp-port.md.
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "adapters/adapters.hpp"
#include "core/db.hpp"
#include "core/fsx.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/normalize.hpp"
#include "core/store.hpp"
#include "core/text.hpp"

using namespace tdb;
using json::Value;

namespace {

/** A temp folder, removed at the end of the test. */
struct TempDir {
  std::string path;
  TempDir() {
    auto d = fsx::make_temp_dir("tdb-adapters-test-");
    REQUIRE(d);
    path = *d;
  }
  ~TempDir() {
    const auto ok = fsx::remove_all(path);
    CHECK(ok);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
};

/** One source: its records (one record text per line) and Bun's rows for it. */
struct Case {
  std::string_view adapter;
  std::string_view path;
  bool keyed;                 // OpenCode rows: key "<t>:<r.id>" and seq = line number; else key "<10*i>", seq 10*i
  std::string_view records;   // record i (from 0) has id i + 1
  std::string_view want;      // dump() of the archive after Bun's replaceSessions
  std::string_view error;     // String(e) of what Bun threw, or empty
};

// Written by the scratch gen_test.py from unit_cases.ts (inputs) and Bun's archive (want, error).
constexpr std::array<Case, 13> kCases{{
    {"claude", "/h/.claude/projects/p/s1.jsonl", false,
     R"~({"type":"summary","summary":"first summary","sessionId":"s1","cwd":"/w","gitBranch":"main","version":"2.0"}
{"type":"user","uuid":"u1","parentUuid":null,"timestamp":"2025-01-02T03:04:05.678Z","message":{"role":"user","content":"hello"},"isMeta":true,"isSidechain":0}
{"type":"assistant","uuid":"u2","parentUuid":"u1","timestamp":"2025-01-02T03:04:06Z","message":{"role":"assistant","model":"claude-x","usage":{"input_tokens":5},"content":[{"type":"thinking","thinking":""},{"type":"thinking","thinking":"hmm"},{"type":"redacted_thinking","data":"x"},{"type":"text","text":7},{"type":"tool_use","id":"t1","name":"Bash","input":{"command":"ls"}},{"type":"image","source":{"media_type":"image/png","type":"base64"}},{"type":"document","title":"doc"},{"type":"mystery","z":[1,null]},null]}}
{"type":"user","uuid":"u3","logicalParentUuid":"u2","timestamp":"not a date","message":{"content":[{"type":"tool_result","tool_use_id":"t1","content":[{"text":"a"},{"type":"image"},"str",{"text":[1,[2,null]]}],"is_error":true},{"type":"web_search_tool_result","content":{"x":1}},{"type":"tool_result","content":"plain"}]}}
{"type":"system","subtype":"compact","content":{"k":"v"},"uuid":"u4","timestamp":1700000000000,"isCompactSummary":true,"isApiErrorMessage":"yes"}
{"type":"attachment","attachment":{"type":"file","content":"body"},"uuid":"u5"}
{"type":"assistant","uuid":"u6","message":{"model":"<synthetic>","content":[]}}
{"type":"ai-title","aiTitle":"AI title"}
not json)~",
     R"~(S "s1" | null | "/w" | "main" | "AI title" | "claude-x" | "2.0" | 1700000000000 | 1735787046000 | null
 M 0 | "u1" | null | "user" | null | 1735787045678 | null | "{\"isMeta\":true}" | 2
  P 0 | "text" | null | null | "hello" | null | 0
 M 1 | "u2" | "u1" | "assistant" | "claude-x" | 1735787046000 | "{\"input_tokens\":5}" | null | 3
  P 0 | "reasoning" | null | null | null | null | 1
  P 1 | "reasoning" | null | null | "hmm" | null | 0
  P 2 | "reasoning" | null | null | null | null | 1
  P 3 | "text" | null | null | "7" | null | 0
  P 4 | "tool_call" | "Bash" | "t1" | "{\"command\":\"ls\"}" | "{\"command\":\"ls\"}" | 0
  P 5 | "image" | null | null | null | "{\"mediaType\":\"image/png\",\"sourceType\":\"base64\"}" | 0
  P 6 | "file" | null | null | null | "{\"title\":\"doc\"}" | 0
  P 7 | "data" | null | null | null | "{\"type\":\"mystery\",\"z\":[1,null]}" | 0
  P 8 | "data" | null | null | null | "null" | 0
 M 2 | "u3" | "u2" | "user" | null | null | null | null | 4
  P 0 | "tool_result" | null | "t1" | "a\n[image]\n[undefined]\n1,2," | "{\"isError\":true}" | 0
  P 1 | "tool_result" | null | null | "{\"x\":1}" | null | 0
  P 2 | "tool_result" | null | null | "plain" | null | 0
 M 3 | "u4" | null | "system" | null | 1700000000000 | null | "{\"isCompactSummary\":true,\"isApiErrorMessage\":true}" | 5
  P 0 | "system" | null | null | "{\"k\":\"v\"}" | "{\"subtype\":\"compact\"}" | 0
 M 4 | "u5" | null | "attachment" | null | null | null | null | 6
  P 0 | "data" | null | null | "body" | "{\"type\":\"file\",\"content\":\"body\"}" | 0
 M 5 | "u6" | null | "assistant" | "<synthetic>" | null | null | null | 7)~",
     ""},
    {"claude", "/h/.claude/projects/p/s1/subagents/agent-a1.jsonl", false,
     R"~({"type":"user","sessionId":"s1","agentId":"a1","uuid":"x1","message":{"role":"user","content":"sub"},"timestamp":"2025-01-02T03:04:05Z"})~",
     R"~(S "s1/agent-a1" | "s1" | null | null | null | null | null | 1735787045000 | 1735787045000 | null
 M 0 | "x1" | null | "user" | null | 1735787045000 | null | null | 1
  P 0 | "text" | null | null | "sub" | null | 0)~",
     ""},
    {"claude", "/h/.claude/projects/p/empty.jsonl", false,
     R"~({"type":"progress"})~",
     R"~()~",
     ""},
    {"claude", "/h/.claude/projects/p/bad.jsonl", false,
     R"~({"type":"user","message":{"content":[{"type":"tool_result","content":[null]}]}})~",
     R"~()~",
     "TypeError: null is not an object (evaluating 'c.text')"},
    {"codex", "/h/.codex/sessions/2025/01/02/rollout-a.jsonl", false,
     R"~({"timestamp":"2025-01-02T03:04:05Z","type":"session_meta","payload":{"id":"cx1","cwd":"/w","cli_version":"0.5","git":{"branch":"dev","sha":"abc"},"originator":"cli","base_instructions":{"text":"be nice"}}}
{"timestamp":"2025-01-02T03:04:06Z","type":"turn_context","payload":{"model":"gpt-5"}}
{"timestamp":"2025-01-02T03:04:07Z","type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"hi"},{"type":"input_image","image_url":"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx😀tail"},{"type":"output_text","z":1}]}}
{"timestamp":"2025-01-02T03:04:08Z","type":"response_item","payload":{"type":"function_call","name":"shell","call_id":"c1","arguments":"{\"cmd\":\"ls\"}","status":"completed"}}
{"type":"response_item","payload":{"type":"local_shell_call","call_id":"c2","action":{"command":["ls"]}}}
{"type":"response_item","payload":{"type":"function_call_output","call_id":"c1","output":{"content":"out","ok":true}}}
{"type":"response_item","payload":{"type":"custom_tool_call_output","call_id":"c3","output":"plain"}}
{"type":"response_item","payload":{"type":"web_search_call","action":{"query":"q"}}}
{"type":"response_item","payload":{"type":"reasoning","summary":[{"text":"one"},{"text":""},{"text":2}],"content":"abc","encrypted_content":"zz"}}
{"type":"response_item","payload":{"type":"reasoning","summary":[],"encrypted_content":"zz"}}
{"type":"compacted","payload":{"message":"summary text"}}
{"type":"event_msg","payload":{"type":"agent_message"}}
{"type":"response_item","payload":{"type":"other","v":1}})~",
     R"~(S "cx1" | null | "/w" | "dev" | null | "gpt-5" | "0.5" | 1735787045000 | 1735787048000 | "{\"originator\":\"cli\",\"git\":{\"branch\":\"dev\",\"sha\":\"abc\"}}"
 M 0 | null | null | "system" | null | 1735787045000 | null | null | 1
  P 0 | "system" | null | null | "be nice" | null | 0
 M 1 | null | null | "user" | null | 1735787047000 | null | null | 3
  P 0 | "text" | null | null | "hi" | null | 0
  P 1 | "image" | null | null | null | "{\"url\":\"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\\ud83d\"}" | 0
  P 2 | "text" | null | null | "{\"type\":\"output_text\",\"z\":1}" | null | 0
 M 2 | null | null | "assistant" | "gpt-5" | 1735787048000 | null | null | 4
  P 0 | "tool_call" | "shell" | "c1" | "{\"cmd\":\"ls\"}" | "{\"status\":\"completed\"}" | 0
 M 3 | null | null | "assistant" | "gpt-5" | null | null | null | 5
  P 0 | "tool_call" | "local_shell_call" | "c2" | "{\"command\":[\"ls\"]}" | null | 0
 M 4 | null | null | "tool" | null | null | null | null | 6
  P 0 | "tool_result" | null | "c1" | "out" | null | 0
 M 5 | null | null | "tool" | null | null | null | null | 7
  P 0 | "tool_result" | null | "c3" | "plain" | null | 0
 M 6 | null | null | "assistant" | "gpt-5" | null | null | null | 8
  P 0 | "tool_call" | "web_search" | null | "{\"query\":\"q\"}" | "{}" | 0
 M 7 | null | null | "assistant" | "gpt-5" | null | null | null | 9
  P 0 | "reasoning" | null | null | "one\n\n2" | null | 0
 M 8 | null | null | "assistant" | "gpt-5" | null | null | null | 10
  P 0 | "reasoning" | null | null | null | null | 1
 M 9 | null | null | "system" | null | null | null | null | 11
  P 0 | "summary" | null | null | "summary text" | null | 0
 M 10 | null | null | "assistant" | "gpt-5" | null | null | null | 13
  P 0 | "data" | null | null | null | "{\"type\":\"other\",\"v\":1}" | 0)~",
     ""},
    {"cursor-cli", "/h/.config/cursor/chats/w/agent-1/store.db", false,
     R"~({"t":"meta","r":{"key":"0","value":{"$hexjson":"{\"agentId\":\"agent-1\",\"latestRootBlobId\":\"rootB\",\"name\":\"Chat\",\"lastUsedModel\":\"gpt-5\",\"createdAt\":1700000000000,\"mode\":\"agent\",\"approvalMode\":\"auto\"}"}}}
{"t":"blobs","r":{"id":"0101010101010101010101010101010101010101010101010101010101010101","data":{"$utf8":"{\"role\":\"system\",\"content\":\"sys\"}"}}}
{"t":"blobs","r":{"id":"0202020202020202020202020202020202020202020202020202020202020202","data":{"$utf8":"{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"},{\"type\":\"image\",\"mediaType\":\"image/png\"}]}"}}}
{"t":"blobs","r":{"id":"0303030303030303030303030303030303030303030303030303030303030303","data":{"$utf8":"{\"role\":\"assistant\",\"content\":[{\"type\":\"reasoning\",\"text\":\"\"},{\"type\":\"text\",\"text\":\"a\",\"providerOptions\":{\"cursor\":{\"modelName\":\"m1\"}}},{\"type\":\"tool-call\",\"toolName\":\"read\",\"toolCallId\":\"k1\",\"args\":{\"p\":1}}]}"}}}
{"t":"blobs","r":{"id":"0404040404040404040404040404040404040404040404040404040404040404","data":{"$utf8":"{\"role\":\"tool\",\"content\":[{\"type\":\"tool-result\",\"toolName\":\"read\",\"toolCallId\":\"k1\",\"result\":\"ok\",\"isError\":true},{\"type\":\"file\",\"mimeType\":\"text/plain\",\"filename\":\"f\"},null]}"}}}
{"t":"blobs","r":{"id":"0505050505050505050505050505050505050505050505050505050505050505","data":{"$utf8":"{\"role\":\"user\",\"content\":\"sub task\"}"}}}
{"t":"blobs","r":{"id":"0606060606060606060606060606060606060606060606060606060606060606","data":{"$utf8":"{\"role\":\"assistant\",\"content\":[{\"type\":\"redacted-reasoning\"},{\"type\":\"text\",\"text\":\"b\",\"providerOptions\":{\"cursor\":{\"modelName\":\"m2\"}}}]}"}}}
{"t":"blobs","r":{"id":"tooljson","data":{"$utf8":"{\"not\":\"a message\"}"}}}
{"t":"blobs","r":{"id":"rootA","data":{"$b64":"CiABAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQogAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgIKIAMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDqgENCgUvcmVwbxIEbWFpbg=="}}}
{"t":"blobs","r":{"id":"rootB","data":{"$b64":"CiABAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQogAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgIKIAMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDCiAEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBKoBDQoFL3JlcG8SBG1haW4="}}}
{"t":"blobs","r":{"id":"rootSub","data":{"$b64":"CiABAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQogBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUKIAYGBgYGBgYGBgYGBgYGBgYGBgYGBgYGBgYGBgYGBgYG"}}}
{"t":"blobs","r":{"id":"rootUnknown","data":{"$b64":"CiABAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQogCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQk="}}}
{"t":"blobs","r":{"id":"junk","data":{"$b64":"Cw=="}}})~",
     R"~(S "agent-1" | null | "/repo" | "main" | "Chat" | "gpt-5" | null | 1700000000000 | null | "{\"mode\":\"agent\",\"approvalMode\":\"auto\",\"roots\":2}"
 M 0 | "0101010101010101010101010101010101010101010101010101010101010101" | null | "system" | null | null | null | null | 2
  P 0 | "text" | null | null | "sys" | null | 0
 M 1 | "0202020202020202020202020202020202020202020202020202020202020202" | null | "user" | null | null | null | null | 3
  P 0 | "text" | null | null | "q" | null | 0
  P 1 | "image" | null | null | null | "{\"mimeType\":\"image/png\"}" | 0
 M 2 | "0303030303030303030303030303030303030303030303030303030303030303" | null | "assistant" | "m1" | null | null | null | 4
  P 0 | "reasoning" | null | null | null | null | 1
  P 1 | "text" | null | null | "a" | null | 0
  P 2 | "tool_call" | "read" | "k1" | "{\"p\":1}" | "{\"p\":1}" | 0
 M 3 | "0404040404040404040404040404040404040404040404040404040404040404" | null | "tool" | null | null | null | null | 5
  P 0 | "tool_result" | "read" | "k1" | "ok" | "{\"isError\":true}" | 0
  P 1 | "file" | null | null | null | "{\"mimeType\":\"text/plain\",\"filename\":\"f\"}" | 0
  P 2 | "data" | null | null | null | "null" | 0
S "agent-1/sub-050505050505" | "agent-1" | null | null | null | "m2" | null | null | null | "{\"roots\":1}"
 M 0 | "0101010101010101010101010101010101010101010101010101010101010101" | null | "system" | null | null | null | null | 2
  P 0 | "text" | null | null | "sys" | null | 0
 M 1 | "0505050505050505050505050505050505050505050505050505050505050505" | null | "user" | null | null | null | null | 6
  P 0 | "text" | null | null | "sub task" | null | 0
 M 2 | "0606060606060606060606060606060606060606060606060606060606060606" | null | "assistant" | "m2" | null | null | null | 7
  P 0 | "reasoning" | null | null | null | null | 1
  P 1 | "text" | null | null | "b" | null | 0)~",
     ""},
    {"cursor-cli", "/h/.cursor/chats/w/agent-2/store.db", false,
     R"~({"t":"blobs","r":{"id":"0101010101010101010101010101010101010101010101010101010101010101","data":{"$utf8":"{\"role\":\"user\",\"content\":\"x\"}"}}}
{"t":"blobs","r":{"id":"0202020202020202020202020202020202020202020202020202020202020202","data":{"$utf8":"{\"role\":\"user\",\"content\":\"y\"}"}}}
{"t":"blobs","r":{"id":"r1","data":{"$b64":"CiABAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQ=="}}}
{"t":"blobs","r":{"id":"r2","data":{"$b64":"CiACAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAg=="}}}
{"t":"blobs","r":{"id":"r3","data":{"$b64":"CiACAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAg=="}}})~",
     R"~(S "agent-2/sub-010101010101" | "agent-2" | null | null | null | null | null | null | null | "{\"roots\":1}"
 M 0 | "0101010101010101010101010101010101010101010101010101010101010101" | null | "user" | null | null | null | null | 1
  P 0 | "text" | null | null | "x" | null | 0
S "agent-2" | null | null | null | null | null | null | null | null | "{\"roots\":2}"
 M 0 | "0202020202020202020202020202020202020202020202020202020202020202" | null | "user" | null | null | null | null | 2
  P 0 | "text" | null | null | "y" | null | 0)~",
     ""},
    {"cursor-cli", "/h/.cursor/chats/w/agent-3/store.db", false,
     R"~({"t":"blobs","r":{"id":"0101010101010101010101010101010101010101010101010101010101010101","data":{"$utf8":"{\"role\":\"user\",\"content\":\"x\"}"}}}
{"t":"blobs","r":{"id":"r1","data":{"$b64":"CiABAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAaoBAgqA"}}})~",
     R"~()~",
     "Error: truncated varint"},
    {"cursor-transcripts", "/h/.cursor/projects/ws1/agent-transcripts/t1.jsonl", false,
     R"~({"role":"user","message":{"content":"hello"}}
{"role":"assistant","message":{"content":[{"type":"text","text":"x"},{"type":"tool_use","name":"Read","id":"i1","input":{"a":1}},{"type":"image"}]}}
{"message":{"content":"no role"}})~",
     R"~(S "t1" | null | null | null | null | null | null | null | null | "{\"lossy\":true,\"workspace\":\"projects\"}"
 M 0 | null | null | "user" | null | null | null | null | 1
  P 0 | "text" | null | null | "hello" | null | 0
 M 1 | null | null | "assistant" | null | null | null | null | 2
  P 0 | "text" | null | null | "x" | null | 0
  P 1 | "tool_call" | "Read" | "i1" | "{\"a\":1}" | "{\"a\":1}" | 0
  P 2 | "data" | null | null | null | "{\"type\":\"image\"}" | 0)~",
     ""},
    {"gemini", "/h/.gemini/tmp/ph/chats/session-1.json", false,
     R"~({"sessionId":"old","messages":[]}
{"sessionId":"g1","projectHash":"ph","startTime":"2025-01-02T03:04:05Z","lastUpdated":"2025-01-02T04:00:00Z","messages":[{"id":"m1","type":"user","content":[{"text":"hi"},{"inline":1}],"timestamp":"2025-01-02T03:04:05Z"},{"id":"m2","type":"gemini","content":"answer","model":"gemini-pro","tokens":{"input":3},"thoughts":[{"subject":"S1","description":"D1"},{"subject":"","description":"D2"},{}],"toolCalls":[{"name":"ls","id":"c1","args":{"d":"."},"result":[{"out":1}],"status":"success"},{"name":"rm","id":"c2","args":{}}]}]})~",
     R"~(S "g1" | null | null | null | null | "gemini-pro" | null | 1735787045000 | 1735790400000 | "{\"projectHash\":\"ph\"}"
 M 0 | "m1" | null | "user" | null | 1735787045000 | null | null | 2
  P 0 | "text" | null | null | "hi" | null | 0
  P 1 | "data" | null | null | null | "{\"inline\":1}" | 0
 M 1 | "m2" | null | "assistant" | "gemini-pro" | null | "{\"input\":3}" | null | 2
  P 0 | "reasoning" | null | null | null | null | 0
  P 1 | "reasoning" | null | null | "D2" | null | 0
  P 2 | "reasoning" | null | null | "S1: D1" | null | 0
  P 3 | "text" | null | null | "answer" | null | 0
  P 4 | "tool_call" | "ls" | "c1" | "{\"d\":\".\"}" | "{\"d\":\".\"}" | 0
  P 5 | "tool_result" | "ls" | "c1" | "[{\"out\":1}]" | "{\"status\":\"success\"}" | 0
  P 6 | "tool_call" | "rm" | "c2" | "{}" | "{}" | 0)~",
     ""},
    {"gemini", "/h/.gemini/tmp/ph/chats/session-2.jsonl", false,
     R"~({"sessionId":"g2","projectHash":"ph","startTime":"2025-01-02T03:04:05Z"}
{"id":"m1","type":"user","content":"first"}
{"id":"m2","type":"gemini","content":"x","model":"gemini-flash","thoughts":"ab"}
{"id":"m1","type":"user","content":"edited"}
{"type":"info","content":"no id"}
{"$set":{"lastUpdated":"2025-01-03T00:00:00Z","projectHash":"ph2"}})~",
     R"~(S "g2" | null | null | null | null | "gemini-flash" | null | 1735787045000 | 1735862400000 | "{\"projectHash\":\"ph2\"}"
 M 0 | "m1" | null | "user" | null | null | null | null | 4
  P 0 | "text" | null | null | "edited" | null | 0
 M 1 | "m2" | null | "assistant" | "gemini-flash" | null | null | null | 3
  P 0 | "reasoning" | null | null | null | null | 0
  P 1 | "reasoning" | null | null | null | null | 0
  P 2 | "text" | null | null | "x" | null | 0
 M 2 | null | null | "info" | null | null | null | null | 5
  P 0 | "text" | null | null | "no id" | null | 0)~",
     ""},
    {"opencode", "/h/.local/share/opencode/opencode.db", true,
     R"~({"t":"session","r":{"id":"s1","parent_id":null,"directory":"/w","title":"Old","version":"1.0","time_created":100,"time_updated":200,"slug":"sl","project_id":"p1"}}
{"t":"message","r":{"id":"m2","session_id":"s1","time_created":120,"data":"{\"role\":\"assistant\",\"parentID\":\"m1\",\"modelID\":\"big\",\"providerID\":\"prov\",\"cost\":0.5,\"agent\":\"build\"}"}}
{"t":"message","r":{"id":"m1","session_id":"s1","time_created":110,"data":"{\"role\":\"user\",\"model\":{\"modelID\":\"mm\",\"providerID\":\"pp\"}}"}}
{"t":"part","r":{"id":"b","message_id":"m2","time_created":121,"data":"{\"type\":\"text\",\"text\":\"B\",\"synthetic\":true}"}}
{"t":"part","r":{"id":"A","message_id":"m2","time_created":121,"data":"{\"type\":\"tool\",\"tool\":\"bash\",\"callID\":\"c1\",\"state\":{\"input\":{\"cmd\":\"ls\"},\"output\":\"files\",\"status\":\"completed\",\"title\":\"ls\"}}"}}
{"t":"part","r":{"id":"a","message_id":"m2","time_created":121,"data":"{\"type\":\"step-finish\",\"tokens\":{\"output\":9}}"}}
{"t":"part","r":{"id":"c","message_id":"m2","time_created":119,"data":"{\"type\":\"file\",\"mime\":\"image/png\",\"filename\":\"x.png\",\"url\":\"data:image/png;base64,AA\"}"}}
{"t":"part","r":{"id":"d","message_id":"m1","time_created":111,"data":"{\"type\":\"reasoning\",\"text\":\"\"}"}}
{"t":"part","r":{"id":"e","message_id":"m1","time_created":112,"data":"{\"type\":\"compaction\",\"auto\":true}"}}
{"t":"part","r":{"id":"f","message_id":"m1","time_created":113,"data":"{\"type\":\"subtask\",\"prompt\":\"do it\"}"}}
{"t":"part","r":{"id":"g","message_id":"m1","time_created":114,"data":"{\"type\":\"tool\",\"name\":\"read\",\"id\":\"g1\",\"input\":{\"f\":1}}"}}
{"t":"session","r":{"id":"s1","parent_id":null,"directory":"/w","title":"New","version":"1.1","time_created":100,"time_updated":300,"slug":"sl","project_id":"p1"}}
{"t":"session_v2","r":{"id":"s1","time_created":1}}
{"t":"session_v2","r":{"id":"s2","parent_id":"s1","title":null,"directory":"/v","version":"2","time_created":400,"time_updated":500,"slug":"v2s","project_id":"p1","cost":1.25}}
{"t":"session_message","r":{"id":"v1","session_id":"s2","seq":2,"type":"assistant","time_created":410,"data":"{\"text\":\"reply\",\"content\":[{\"type\":\"tool\",\"tool\":\"grep\",\"input\":\"q\",\"result\":null}],\"model\":{\"id\":\"v2m\"},\"tokens\":{\"o\":1}}"}}
{"t":"session_message","r":{"id":"v0","session_id":"s2","seq":1,"type":"system","time_created":405,"data":"{\"text\":\"sys prompt\"}"}}
{"t":"project","r":{"id":"p1","worktree":"/w"}})~",
     R"~(S "s1" | null | "/w" | null | "New" | "big" | "1.1" | 100 | 300 | "{\"slug\":\"sl\",\"projectId\":\"p1\"}"
 M 0 | "m1" | null | "user" | "mm" | 110 | null | "{\"provider\":\"pp\"}" | 3
  P 0 | "reasoning" | null | null | null | null | 1
  P 1 | "summary" | null | null | null | "{\"type\":\"compaction\",\"auto\":true}" | 0
  P 2 | "data" | null | null | "do it" | "{\"type\":\"subtask\",\"prompt\":\"do it\"}" | 0
  P 3 | "tool_call" | "read" | "g1" | "{\"f\":1}" | "{\"f\":1}" | 0
 M 1 | "m2" | "m1" | "assistant" | "big" | 120 | "[{\"output\":9}]" | "{\"agent\":\"build\",\"provider\":\"prov\",\"cost\":0.5}" | 2
  P 0 | "file" | null | null | null | "{\"mime\":\"image/png\",\"filename\":\"x.png\"}" | 0
  P 1 | "tool_call" | "bash" | "c1" | "{\"cmd\":\"ls\"}" | "{\"cmd\":\"ls\"}" | 0
  P 2 | "tool_result" | "bash" | "c1" | "files" | "{\"status\":\"completed\",\"title\":\"ls\"}" | 0
  P 3 | "text" | null | null | "B" | "{\"synthetic\":true}" | 0
S "s2" | "s1" | "/v" | null | null | "v2m" | "2" | 400 | 500 | "{\"slug\":\"v2s\",\"projectId\":\"p1\",\"v2\":true,\"cost\":1.25}"
 M 0 | "v0" | null | "system" | null | 405 | null | null | 16
  P 0 | "system" | null | null | "sys prompt" | null | 0
 M 1 | "v1" | null | "assistant" | "v2m" | 410 | "{\"o\":1}" | null | 15
  P 0 | "text" | null | null | "reply" | null | 0
  P 1 | "tool_call" | "grep" | null | "q" | "\"q\"" | 0
  P 2 | "tool_result" | "grep" | null | null | "{}" | 0)~",
     ""},
    {"opencode", "/h/.local/share/opencode/opencode.db", false,
     R"~({"t":"constructor","r":{}})~",
     R"~()~",
     "TypeError: (rows[o.t] ?" "?= []).push is not a function. (In '(rows[o.t] ?" "?= []).push({ ...o.r, __rid: r.id })', '(rows[o.t] ?" "?= []).push' is undefined)"},
}};

/** Parses JSON text that the test knows is valid. */
Value parse(std::string_view s) {
  auto v = json::parse(s);
  REQUIRE(v);
  return v.value_or(Value());
}

/** Joins strings with a separator. */
std::string join(const std::vector<std::string>& items, std::string_view sep) {
  std::string out;
  for (size_t i = 0; i < items.size(); ++i) out += (i ? std::string(sep) : "") + items[i];
  return out;
}

/** JSON.stringify of a value that has a JSON form. */
std::string to_json(const Value& v) {
  const auto s = json::stringify(v);
  REQUIRE(s);
  return s.value_or("");
}

/** The stored records of a case. */
std::vector<store::StoredRecord> records_of(const Case& c) {
  std::vector<store::StoredRecord> out;
  size_t start = 0;
  for (int64_t n = 0; start <= c.records.size() && n < 1000; ++n) {
    const size_t end = std::min(c.records.find('\n', start), c.records.size());
    const std::string_view line = c.records.substr(start, end - start);
    start = end + 1;
    std::string key = std::to_string(n * 10);
    int64_t seq = n * 10;
    if (c.keyed) {
      const Value o = parse(line);
      key = std::string(o["t"].str()) + ":" + std::string(o["r"]["id"].str());
      seq = n + 1;
    }
    out.push_back({n + 1, key, seq, std::string(line)});
  }
  return out;
}

/** A column the way the goldens spell it: null, an integer, r<JS number> for a real, or JSON-quoted text. */
std::string show(const db::Stmt& st, int i) {
  switch (st.col_type(i)) {
    case db::Type::null:
      return "null";
    case db::Type::integer:
      return std::to_string(st.col_int(i));
    case db::Type::real:
      return "r" + text::js_number(st.col_double(i));
    case db::Type::text:
      return json::quote(st.col_text(i));
    case db::Type::blob:
      return "blob";
  }
  return "?";
}

/** Every row of a query with one int64 parameter: column 0 goes to `ids`, the others are shown after `tag`. */
std::vector<std::string> rows(db::Db& d, std::string_view sql, int64_t arg, std::string_view tag,
                              std::vector<int64_t>& ids) {
  auto st = d.prepare(sql);
  REQUIRE(st);
  REQUIRE(st->bind_all(arg));
  std::vector<std::string> out;
  for (int n = 0; n < 100000; ++n) {
    const auto more = st->step();
    REQUIRE(more);
    if (!*more) break;
    std::string line(tag);
    for (int i = 1; i < st->col_count(); ++i) line += (i > 1 ? " | " : " ") + show(*st, i);
    out.push_back(line);
    ids.push_back(st->col_int(0));
  }
  return out;
}

/** The normalized rows of source file 1: S, M and P lines, children under their parent. */
std::string dump(db::Db& d) {
  std::vector<std::string> out;
  std::vector<int64_t> sids;
  const auto sessions = rows(d,
                             "select id, external_id, parent_external_id, cwd, git_branch, title, model, agent_version, "
                             "started_at, ended_at, meta from sessions where source_file_id = ? order by id",
                             1, "S", sids);
  for (size_t s = 0; s < sids.size(); ++s) {
    out.push_back(sessions[s]);
    std::vector<int64_t> mids;
    const auto messages = rows(d,
                               "select id, seq, external_id, parent_external_id, role, model, created_at, usage, meta, "
                               "record_id from messages where session_id = ? order by seq",
                               sids[s], " M", mids);
    for (size_t m = 0; m < mids.size(); ++m) {
      out.push_back(messages[m]);
      std::vector<int64_t> pids;
      const auto parts = rows(d,
                              "select id, idx, kind, tool_name, tool_call_id, text, data, opaque from parts where "
                              "message_id = ? order by idx",
                              mids[m], "  P", pids);
      out.insert(out.end(), parts.begin(), parts.end());
    }
  }
  return join(out, "\n");
}

/** A fresh in-memory archive with one machine and source file 1. */
db::Db memory_archive(Log& log) {
  auto d = db::open_archive(":memory:", log);
  REQUIRE(d);
  REQUIRE(d->exec("insert into machines (hostname, os) values ('h', 'linux');"
                  "insert into source_files (machine_id, adapter, kind, path) values (1, 'a', 'x', '/x')"));
  return std::move(*d);
}

/** Normalizes a case into file 1 inside a transaction, like ingest. Returns the dump and the error text. */
std::pair<std::string, std::string> run_case(const Case& c, Log& log) {
  db::Db d = memory_archive(log);
  const auto found = adapters::by_name(c.adapter);
  REQUIRE(found);
  const adapters::Adapter a = found.value_or(adapters::kAdapters[0]);
  REQUIRE(d.exec("begin"));
  auto sessions = adapters::normalize(a.id, records_of(c), c.path, log);
  auto n = sessions ? norm::replace_sessions(d, 1, a.agent, *sessions)
                    : Result<norm::Counts>(std::unexpected(sessions.error()));
  REQUIRE(d.exec(n ? "commit" : "rollback"));
  return {dump(d), n ? "" : n.error().message};
}

/** Fields of protoFields as Bun printed them: "<f>/<w>/<number or hex bytes>", space-separated, or the error. */
std::string fields(const std::vector<uint8_t>& bytes) {
  const std::string b(bytes.begin(), bytes.end());
  const auto fs = adapters::detail::proto_fields(b);
  if (!fs) return fs.error().message;
  std::vector<std::string> out;
  for (const auto& f : *fs) {
    out.push_back(text::js_number(f.f) + "/" + std::to_string(f.w) + "/" +
                  (f.w == 0 ? text::js_number(f.num) : text::hex_encode(f.bytes)));
  }
  return join(out, " ");
}

/** `head`, then `n` copies of byte `b`, then `tail`. */
std::vector<uint8_t> repeat(std::vector<uint8_t> head, size_t n, uint8_t b, const std::vector<uint8_t>& tail) {
  head.insert(head.end(), n, b);
  head.insert(head.end(), tail.begin(), tail.end());
  return head;
}

/** Number(v) as Bun printed it ("-0" for negative zero). */
std::string number(const Value& v) {
  const double n = norm::to_number(v);
  return n == 0 && std::signbit(n) ? "-0" : text::js_number(n);
}

/** typeof() of a column. */
std::string_view sql_type(db::Type t) {
  switch (t) {
    case db::Type::null:
      return "null";
    case db::Type::integer:
      return "integer";
    case db::Type::real:
      return "real";
    case db::Type::text:
      return "text";
    case db::Type::blob:
      return "blob";
  }
  return "?";
}

/** Stores one session whose messages have these created_at values; returns "<typeof> <value>" of both times. */
std::string fallback(db::Db& d, std::vector<Value> times) {
  norm::Session s;
  s.external_id = "x";
  for (auto& t : times) s.messages.push_back(norm::Message{.role = "user", .created_at = std::move(t)});
  REQUIRE(d.exec("delete from sessions"));
  const auto n = norm::replace_sessions(d, 1, "a", {s});
  if (!n) return n.error().message;
  auto st = d.prepare("select started_at, ended_at from sessions");
  REQUIRE(st);
  const auto more = st->step();
  REQUIRE(more);
  REQUIRE(*more);
  std::vector<std::string> out;
  for (int i = 0; i < 2; ++i) {
    const db::Type t = st->col_type(i);
    const std::string v = t == db::Type::text ? st->col_text(i) : show(*st, i);
    out.push_back(std::string(sql_type(t)) + " " + (t == db::Type::real ? v.substr(1) : v));
  }
  return join(out, " / ");
}

/** Creates each home-relative file (with its folders) under `home`. */
void make_tree(const std::string& home, const std::vector<std::string_view>& files) {
  for (const auto f : files) {
    const std::string p = home + "/" + std::string(f);
    REQUIRE(fsx::mkdirs(p.substr(0, p.rfind('/'))));
    REQUIRE(fsx::write_file(p, "x"));
  }
}

/** discover() as lines "<adapter> <kind> <home-relative path> <tables JSON> <ignore JSON>", like the Bun script. */
std::string discovered(const std::string& home, const adapters::Adapter& a, std::string_view platform, Log& log) {
  std::string prefix = home + "/";
  for (char& ch : prefix) ch = ch == '\\' ? '/' : ch;  // found paths use '/' separators
  std::vector<std::string> out;
  for (const auto& s : adapters::discover(a.id, home, platform, log)) {
    CHECK(s.path.starts_with(prefix));
    json::Object ignore;
    for (const auto& [table, cols] : s.ignore) ignore.emplace_back(table, json::Array(cols.begin(), cols.end()));
    Value tables = nullptr;
    if (const auto& t = s.tables) tables = json::Array(t->begin(), t->end());
    out.push_back(std::string(a.name) + " " + s.kind + " " + s.path.substr(prefix.size()) + " " + to_json(tables) +
                  " " + (ignore.empty() ? "null" : to_json(Value(ignore))));
  }
  return join(out, "\n");
}

}  // namespace

TEST_CASE("adapters normalize the handwritten cases like Bun") {
  Log log(Log::Level::error);
  for (const Case& c : kCases) {
    INFO(std::string(c.path));
    const auto [got, error] = run_case(c, log);
    CHECK(got == std::string(c.want));
    CHECK(error == std::string(c.error));
  }
}

TEST_CASE("cursor-cli logs at debug when the latest root is missing") {
  Log log(Log::Level::debug);
  log.enable_queue(100);
  const auto cursor_entries = [&log] {
    std::vector<Log::Entry> out;
    for (auto& e : log.drain()) {
      if (e.scope != "db") out.push_back(std::move(e));  // skip the migrations of the in-memory archive
    }
    return out;
  };
  static_cast<void>(run_case(kCases[5], log));  // meta names rootB: no log
  CHECK(cursor_entries().empty());
  static_cast<void>(run_case(kCases[6], log));  // no meta
  const auto entries = cursor_entries();
  REQUIRE(entries.size() == 1);
  CHECK(entries[0].level == Log::Level::debug);
  CHECK(entries[0].scope == "cursor");
  CHECK(entries[0].msg == "latest root not found; using largest conversation as main");
  CHECK(to_json(entries[0].data) == R"({"path":"/h/.cursor/chats/w/agent-2/store.db"})");
}

TEST_CASE("proto_fields decodes like protoFields") {
  CHECK(fields({0x08, 0x96, 0x01, 0x12, 0x03, 0x61, 0x62, 0x63, 0x1d, 1, 2, 3, 4, 0x21, 1, 2, 3, 4, 5, 6, 7, 8}) ==
        "1/0/150 2/2/616263 3/5/01020304 4/1/0102030405060708");
  CHECK(fields({0x09, 1, 2, 3}) == "1/1/010203");  // a fixed64 field is cut at the end
  CHECK(fields(repeat({}, 160, 0x80, {0x01, 0x05})) == "NaN/0/5");  // the key overflows to Infinity: f is NaN, w is 0
  CHECK(fields(repeat({}, 150, 0xff, {0x7f, 0x08, 0x07})) == "Error: wire type 7");
  CHECK(fields(repeat({0x0a}, 150, 0x80, {0x01, 0x41})) == "1/2/");  // a NaN length: an empty field, then the loop ends
  CHECK(fields({0x08, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01}) == "1/0/18446744073709552000");
  CHECK(fields({0x82, 0x80, 0x80, 0x80, 0x80, 0x01, 0x00}) == "4294967296/2/");
  CHECK(fields({0x0a, 0x80}) == "Error: truncated varint");
  CHECK(fields({0x0a, 0x20, 1, 2}) == "Error: length overrun");
  CHECK(fields({0x0b}) == "Error: wire type 3");
  CHECK(fields({0x0f}) == "Error: wire type 7");
}

TEST_CASE("str, ts, Number() and String() follow JS") {
  CHECK(norm::str(nullptr).is_null());
  CHECK(norm::str(Value()).is_null());
  CHECK(norm::str("x").str() == "x");
  CHECK(norm::str(5).str() == "5");
  CHECK(norm::str(true).str() == "true");
  CHECK(norm::str(json::object({{"a", json::Array{1, json::Undefined{}}}})).str() == R"({"a":[1,null]})");
  CHECK(norm::str(json::Array{json::Undefined{}, 2}).str() == "[null,2]");

  CHECK(norm::ts("1970-01-01T00:00:00.000Z").is_undefined());  // 0 is falsy
  CHECK(norm::ts("2025-01-02").num() == 1735776000000);
  CHECK(norm::ts("x").is_undefined());
  CHECK(norm::ts(5).num() == 5);
  CHECK(norm::ts(0).num() == 0);
  CHECK(norm::ts(nullptr).is_undefined());
  CHECK(norm::ts("").is_undefined());

  const std::vector<std::pair<std::string_view, std::string_view>> strings{
      {" 0x1F ", "31"}, {"5.", "5"}, {".5e1", "5"}, {"-0", "-0"}, {"1e400", "Infinity"}, {"+.5", "0.5"},
      {"0b101", "5"}, {"-0x5", "NaN"}, {"1_0", "NaN"}, {"\u00a0 7 \ufeff", "7"}, {"", "0"}, {"  ", "0"},
      {"0o17", "15"}, {"0x", "NaN"}, {"1e", "NaN"}, {".", "NaN"}, {"00012", "12"}, {"Infinity", "Infinity"},
      {"-Infinity", "-Infinity"}, {"infinity", "NaN"}, {"12px", "NaN"}, {"1.7976931348623159e308", "Infinity"},
      {"0.1e-400", "0"}, {"9007199254740993", "9007199254740992"}};
  for (const auto& [in, want] : strings) {
    INFO(in);
    CHECK(number(in) == want);
  }
  CHECK(number(parse(R"([[" 3 "]])")) == "3");
  CHECK(number(parse("[]")) == "0");
  CHECK(number(parse("[1,2]")) == "NaN");
  CHECK(number(parse("[null]")) == "0");
  CHECK(number(parse("[[],[]]")) == "NaN");
  CHECK(number(parse("{}")) == "NaN");
  CHECK(number(true) == "1");
  CHECK(number(nullptr) == "0");

  CHECK(norm::to_string(json::Array{1, parse("[2,null]"), json::Undefined{}, "x"}) == "1,2,,,x");
  CHECK(norm::to_string(parse("[]")).empty());
  CHECK(norm::to_string(parse("{}")) == "[object Object]");
  CHECK(norm::to_string(-0.0) == "0");
  CHECK(norm::to_string(1e21) == "1e+21");
  CHECK(norm::to_string(1.5e-7) == "1.5e-7");
  CHECK(norm::to_string(nullptr) == "null");
  CHECK(norm::to_string(true) == "true");
  CHECK(norm::to_string(parse("[[[]]]")).empty());

  json::Array chars;
  const auto iterated = [&chars](const Value& v, bool spread) {
    const auto items = norm::iterate(v, chars, spread);
    return items ? std::to_string(items->size()) : items.error().message;
  };
  CHECK(iterated("a\U0001F600", false) == "2");  // code points
  CHECK(iterated(nullptr, false) == "0");
  CHECK(iterated(5, false) == "TypeError: number is not iterable");
  CHECK(iterated(true, false) == "TypeError: true is not iterable");
  CHECK(iterated(parse(R"({"a":1})"), false) == "TypeError: {} is not iterable");
  CHECK(iterated(5, true) == "TypeError: Spread syntax requires ...iterable[Symbol.iterator] to be a function");
}

TEST_CASE("decode_value decodes like decodeValue and Buffer.from") {
  const auto bytes = [](std::string_view encoded) {
    const auto d = norm::decode_value(parse(encoded));
    REQUIRE(d);
    REQUIRE(d->bytes);
    return text::hex_encode(*d->bytes);
  };
  CHECK(bytes(R"({"$b64":"AQI="})") == "0102");
  CHECK(bytes(R"({"$b64":"AQI"})") == "0102");
  CHECK(bytes(R"({"$b64":"A Q-I_"})") == "010f88");
  CHECK(bytes(R"({"$b64":"@@AQ=="})") == "01");
  CHECK(bytes(R"({"$b64":[-1,1.7,"x","3",null,true,256,-0.5,"0x10"]})") == "ff0100030001000010");
  const auto utf8 = norm::decode_value(parse(R"({"$utf8":"t"})"));
  REQUIRE(utf8);
  CHECK(utf8->value.str() == "t");
  CHECK(!utf8->bytes);
  const auto hexjson = norm::decode_value(parse(R"({"$hexjson":"{\"a\":1}"})"));
  REQUIRE(hexjson);
  CHECK(hexjson->value.str() == R"({"a":1})");
  const auto plain = norm::decode_value(7);
  REQUIRE(plain);
  CHECK(plain->value.num() == 7);
  const std::string_view prefix =
      "TypeError [ERR_INVALID_ARG_TYPE]: The first argument must be of type string or an instance of Buffer, "
      "ArrayBuffer, or Array or an Array-like Object. Received ";
  const std::vector<std::pair<std::string_view, std::string_view>> bad{
      {R"({"$b64":5})", "type number (5)"},
      {R"({"$b64":-0})", "type number (0)"},
      {R"({"$b64":1e21})", "type number (1e+21)"},
      {R"({"$b64":null})", "null"},
      {R"({"$b64":{}})", "an instance of Object"},
      {R"({"$b64":true})", "type boolean (true)"}};
  for (const auto& [in, received] : bad) {
    const auto d = norm::decode_value(parse(in));
    REQUIRE(!d);
    CHECK(d.error().message == std::string(prefix) + std::string(received));
  }
}

TEST_CASE("replace_sessions fills missing times and binds like bun:sqlite") {
  Log log(Log::Level::error);
  db::Db d = memory_archive(log);
  const auto inf = std::numeric_limits<double>::infinity();
  const std::string_view binding = "TypeError: Binding expected string, TypedArray, boolean, number, bigint or null";
  CHECK(fallback(d, {json::Undefined{}, 0, ""}) == "null null / null null");
  CHECK(fallback(d, {"abc", 0}) == "text abc / text abc");  // one time is stored as it is
  CHECK(fallback(d, {"12", 7, "3"}) == "integer 3 / integer 12");
  CHECK(fallback(d, {"x", 5}) == "null null / null null");  // Math.min gives NaN, bound as NULL
  CHECK(fallback(d, {"-0", 1}) == "integer 0 / integer 1");
  CHECK(fallback(d, {inf, 5}) == "integer 5 / real Infinity");
  CHECK(fallback(d, {parse("[4]"), 9}) == binding);  // the message's created_at fails
  CHECK(fallback(d, {parse("{}"), 2}) == binding);
  CHECK(fallback(d, {true, 3}) == "integer 1 / integer 3");

  REQUIRE(d.exec("delete from sessions"));
  const auto title = norm::replace_sessions(d, 1, "a", {norm::Session{.external_id = "x", .title = parse(R"({"a":1})")}});
  REQUIRE(!title);
  CHECK(title.error().message == binding);
  const auto role = norm::replace_sessions(d, 1, "a", {norm::Session{.external_id = "x", .messages = {norm::Message{}}}});
  REQUIRE(!role);
  CHECK(role.error().message.starts_with("SQLiteError: NOT NULL constraint failed: messages.role"));

  REQUIRE(d.exec("delete from sessions"));
  norm::Message m{.role = "r", .usage = nullptr};
  m.parts.push_back(norm::Part{.kind = norm::PartKind::text, .text = 12, .data = nullptr, .opaque = true});
  const norm::Session s{.external_id = "x", .cwd = 5.5, .title = true, .meta = nullptr, .messages = {m}};
  const auto n = norm::replace_sessions(d, 1, "a", {s});
  REQUIRE(n);
  CHECK(n->sessions == 1);
  CHECK(n->messages == 1);
  CHECK(n->parts == 1);
  std::vector<int64_t> ids;
  CHECK(rows(d, "select id, typeof(title), title, typeof(cwd), cwd, meta from sessions where ? = 1", 1, "S", ids) ==
        std::vector<std::string>{R"(S "text" | "1" | "text" | "5.5" | "null")"});
  CHECK(rows(d, "select id, usage from messages where ? = 1", 1, "M", ids) == std::vector<std::string>{R"(M "null")"});
  CHECK(rows(d, "select id, typeof(text), text, data, opaque from parts where ? = 1", 1, "P", ids) ==
        std::vector<std::string>{R"(P "text" | "12" | "null" | 1)"});
}

TEST_CASE("the registry lists the adapters in TS order") {
  std::vector<std::string> names;
  for (const auto& a : adapters::kAdapters) {
    names.push_back(std::string(a.name) + "/" + std::string(a.agent) + "/" + (a.has_normalize ? "1" : "0"));
  }
  CHECK(join(names, " ") ==
        "cursor-cli/cursor-cli/1 cursor-transcripts/cursor-cli/1 cursor-sdk/cursor-cli/0 cursor-ide/cursor-ide/0 "
        "claude/claude/1 claude-files/claude/0 codex/codex/1 opencode/opencode/1 opencode-files/opencode/0 "
        "gemini/gemini/1 history/history/0");
  const auto g = adapters::by_name("gemini");
  CHECK((g && g->id == adapters::Id::gemini && g->agent == "gemini"));
  CHECK(!adapters::by_name("nope"));
  Log log(Log::Level::error);
  const auto raw = adapters::normalize(adapters::Id::history, {}, "/x", log);
  REQUIRE(!raw);
  CHECK(raw.error().message == "adapter history is raw-only (no normalize)");
}

TEST_CASE("discover finds the same sources as Bun") {
  TempDir home;
  // No .config/Cursor here: next to .config/cursor it is the same folder on Windows and macOS (see the next test).
  make_tree(home.path, {".claude/projects/p1/s1.jsonl", ".claude/projects/p1/s1/subagents/agent-a.jsonl",
                        ".claude/projects/p1/s1/tool-results/t1.txt", ".claude/projects/p1/s1/workflows/w.json",
                        ".claude/projects/p1/s1/subagents/agent-a.meta.json", ".claude/projects/p2/B.jsonl",
                        ".claude/projects/p2/a.jsonl", ".claude/projects/p2/_x.jsonl", ".claude/projects/p2/Z.txt",
                        ".claude/projects/p2/\u00e9.jsonl", ".claude/projects/p2/\U0001F600.jsonl",
                        ".claude/projects/p2/\uFF5A.jsonl", ".claude/history.jsonl",
                        ".codex/sessions/2025/01/02/rollout-1.jsonl", ".codex/archived_sessions/rollout-0.jsonl",
                        ".codex/history.jsonl", ".codex/session_index.jsonl", ".config/cursor/chats/ws/agent/store.db",
                        ".config/cursor/chats/ws/agent/store.db-wal", ".config/cursor/acp-sessions/x/store.db",
                        ".config/cursor/prompt_history.json", ".cursor/chats/ws/agent2/store.db",
                        ".cursor/projects/ws/agent-transcripts/t.jsonl",
                        ".cursor/projects/ws/agent-transcripts/sub/dir/t2.jsonl",
                        ".cursor/projects/ws/sdk-agent-store/a/b.db",
                        "Library/Application Support/Cursor/User/globalStorage/state.vscdb",
                        "AppData/Roaming/Cursor/User/globalStorage/state.vscdb", ".local/share/opencode/opencode.db",
                        ".local/share/opencode/storage/session_diff/ses_1.json",
                        ".local/share/opencode/storage/session_diff/a/ses_2.json", ".gemini/tmp/h/chats/session-1.json",
                        ".gemini/tmp/h/chats/session-2.jsonl", ".gemini/history/h/x", ".gemini/history/y"});
  Log log(Log::Level::error);
  std::vector<std::string> linux_sources;
  for (const auto& a : adapters::kAdapters) {
    const std::string found = discovered(home.path, a, "linux", log);
    if (!found.empty()) linux_sources.push_back(found);
  }
  CHECK(join(linux_sources, "\n") == R"(cursor-cli sqlite .config/cursor/acp-sessions/x/store.db ["meta","blobs"] null
cursor-cli sqlite .config/cursor/chats/ws/agent/store.db ["meta","blobs"] null
cursor-cli sqlite .cursor/chats/ws/agent2/store.db ["meta","blobs"] null
cursor-transcripts jsonl .cursor/projects/ws/agent-transcripts/sub/dir/t2.jsonl null null
cursor-transcripts jsonl .cursor/projects/ws/agent-transcripts/t.jsonl null null
cursor-sdk sqlite .cursor/projects/ws/sdk-agent-store/a/b.db null null
claude jsonl .claude/projects/p1/s1.jsonl null null
claude jsonl .claude/projects/p1/s1/subagents/agent-a.jsonl null null
claude jsonl .claude/projects/p2/B.jsonl null null
claude jsonl .claude/projects/p2/_x.jsonl null null
claude jsonl .claude/projects/p2/a.jsonl null null
claude jsonl .claude/projects/p2/é.jsonl null null
claude jsonl .claude/projects/p2/😀.jsonl null null
claude jsonl .claude/projects/p2/ｚ.jsonl null null
claude-files file .claude/projects/p1/s1/subagents/agent-a.meta.json null null
claude-files file .claude/projects/p1/s1/tool-results/t1.txt null null
claude-files file .claude/projects/p1/s1/workflows/w.json null null
codex jsonl .codex/archived_sessions/rollout-0.jsonl null null
codex jsonl .codex/sessions/2025/01/02/rollout-1.jsonl null null
opencode sqlite .local/share/opencode/opencode.db ["project","session","message","part","todo","session_v2","session_message","session_part"] {"project":["time_active"]}
opencode-files file .local/share/opencode/storage/session_diff/a/ses_2.json null null
opencode-files file .local/share/opencode/storage/session_diff/ses_1.json null null
gemini file .gemini/tmp/h/chats/session-1.json null null
gemini jsonl .gemini/tmp/h/chats/session-2.jsonl null null
history jsonl .claude/history.jsonl null null
history jsonl .codex/history.jsonl null null
history jsonl .codex/session_index.jsonl null null
history file .config/cursor/prompt_history.json null null
history file .gemini/history/h/x null null
history file .gemini/history/y null null)");
}

TEST_CASE("discover picks the Cursor IDE database by platform") {
  TempDir home;
  make_tree(home.path, {".config/Cursor/User/globalStorage/state.vscdb",
                        "Library/Application Support/Cursor/User/globalStorage/state.vscdb",
                        "AppData/Roaming/Cursor/User/globalStorage/state.vscdb"});
  Log log(Log::Level::error);
  const adapters::Adapter ide = adapters::kAdapters[3];
  REQUIRE(ide.id == adapters::Id::cursor_ide);
  const std::string_view tail = R"( ["cursorDiskKV","composerHeaders"] null)";
  CHECK(discovered(home.path, ide, "linux", log) ==
        "cursor-ide sqlite .config/Cursor/User/globalStorage/state.vscdb" + std::string(tail));
  CHECK(discovered(home.path, ide, "darwin", log) ==
        "cursor-ide sqlite Library/Application Support/Cursor/User/globalStorage/state.vscdb" + std::string(tail));
  CHECK(discovered(home.path, ide, "win32", log) ==
        "cursor-ide sqlite AppData/Roaming/Cursor/User/globalStorage/state.vscdb" + std::string(tail));
}

#ifndef _WIN32  // folder permissions: Windows has no mode bits
TEST_CASE("discover warns when one unreadable folder hides a whole pattern") {
  TempDir home;
  make_tree(home.path, {".claude/projects/ok/a.jsonl", ".claude/projects/locked/b.jsonl"});
  const std::string locked = home.path + "/.claude/projects/locked";
  std::error_code ec;
  std::filesystem::permissions(locked, std::filesystem::perms::none, ec);
  REQUIRE(!ec);
  Log log(Log::Level::info);  // the services' default level: a debug line would not show
  log.enable_queue(10);
  const auto sources = adapters::discover(adapters::Id::claude, home.path, "linux", log);
  std::filesystem::permissions(locked, std::filesystem::perms::owner_all, ec);  // so that TempDir can remove it
  CHECK(!ec);
  CHECK(sources.empty());  // like Bun: the readable ok/a.jsonl is dropped with the rest of the pattern
  const auto entries = log.drain();
  REQUIRE(entries.size() == 1);
  CHECK(entries[0].level == Log::Level::warn);
  CHECK(entries[0].scope == "discover");
  CHECK(entries[0].msg == "pattern scan failed; no sources from it");
  const std::string want =
      "{\"home\":" + json::quote(home.path) + R"(,"pattern":".claude/projects/**/*.jsonl","error":"EACCES: )";
  CHECK(to_json(entries[0].data).starts_with(want));
}
#endif
