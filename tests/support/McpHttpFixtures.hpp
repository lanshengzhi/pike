#pragma once

#include "TestDsl.hpp"
#include "pike/support/Sha256.hpp"

#include <array>

namespace pike::testing {

inline std::string DecodeFormComponent(std::string_view t) {
  std::string out;
  auto hx = [](char c) {
    return (c >= '0' && c <= '9')   ? (c - '0')
           : (c >= 'a' && c <= 'f') ? (c - 'a' + 10)
           : (c >= 'A' && c <= 'F') ? (c - 'A' + 10)
                                    : 0;
  };
  for (std::size_t i = 0; i < t.size(); ++i) {
    if (t[i] == '+')
      out.push_back(' ');
    else if (t[i] == '%' && i + 2 < t.size()) {
      out.push_back(static_cast<char>((hx(t[i + 1]) << 4) | hx(t[i + 2])));
      i += 2;
    } else
      out.push_back(t[i]);
  }
  return out;
}

inline std::vector<std::pair<std::string, std::string>> ParseFormBody(
    std::string_view body) {
  std::vector<std::pair<std::string, std::string>> out;
  for (std::size_t s = 0; s <= body.size();) {
    const auto amp = body.find('&', s);
    const auto e =
        body.substr(s, amp == std::string_view::npos ? amp : amp - s);
    if (!e.empty()) {
      const auto eq = e.find('=');
      out.emplace_back(DecodeFormComponent(e.substr(0, eq)),
                       eq == std::string_view::npos
                           ? std::string{}
                           : DecodeFormComponent(e.substr(eq + 1)));
    }
    if (amp == std::string_view::npos) break;
    s = amp + 1;
  }
  return out;
}

inline std::string FormValue(
    const std::vector<std::pair<std::string, std::string>>& f,
    std::string_view k) {
  for (const auto& [fk, fv] : f)
    if (fk == k) return fv;
  return {};
}

inline std::string UrlQueryParam(std::string_view url, std::string_view k) {
  const auto q = url.find('?');
  return q == std::string_view::npos
             ? std::string{}
             : FormValue(ParseFormBody(url.substr(q + 1)), k);
}

inline std::string FixturePkceS256Challenge(std::string_view verifier) {
  const auto d = pike::Sha256Digest(verifier);
  static constexpr std::string_view kB64 =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  out.reserve(43);
  for (std::size_t i = 0; i < 30U; i += 3U) {
    const std::uint32_t blk = (std::uint32_t{d[i]} << 16U) |
                              (std::uint32_t{d[i + 1]} << 8U) |
                              std::uint32_t{d[i + 2]};
    for (int sh : {18, 12, 6, 0}) out.push_back(kB64[(blk >> sh) & 0x3fU]);
  }
  const std::uint32_t tail =
      (std::uint32_t{d[30]} << 16U) | (std::uint32_t{d[31]} << 8U);
  for (int sh : {18, 12, 6}) out.push_back(kB64[(tail >> sh) & 0x3fU]);
  return out;
}

inline bool WriteSeededCredentialStore(
    const std::string& path, std::string_view server_url,
    std::string_view access_token, std::string_view refresh_token,
    std::int64_t expires_at_unix_ms,
    std::string_view client_id = "pike-http-test",
    std::string_view token_endpoint = {},
    std::string_view authorization_endpoint = {}) {
  pike::json::Writer w;
  w.BeginObject();
  w.Key("credentials");
  w.BeginArray();
  w.BeginObject();
  w.Field("server_url", server_url);
  w.Field("access_token", access_token);
  w.Field("refresh_token", refresh_token);
  w.Field("token_type", "Bearer");
  w.Field("scope", "");
  w.Field("expires_at_unix_ms", expires_at_unix_ms);
  w.Field("client_id", client_id);
  if (!token_endpoint.empty()) w.Field("token_endpoint", token_endpoint);
  if (!authorization_endpoint.empty())
    w.Field("authorization_endpoint", authorization_endpoint);
  w.EndObject();
  w.EndArray();
  w.EndObject();
  return pike::test::TryWriteFile(path, w.Finish());
}

class LoopbackBrowser {
 public:
  explicit LoopbackBrowser(pike::EventLoop& loop)
      : loop_(loop), client_(pike::HttpClient::CreateUntraced(loop)) {}
  void Visit(std::string url) {
    const std::size_t i = done_.size();
    done_.push_back(false);
    auto st = client_.Start(
        {.method = "GET",
         .url = std::move(url),
         .connect_timeout = std::chrono::milliseconds{3000},
         .total_timeout = std::chrono::milliseconds{5000}},
        {.on_complete = [this, i](pike::OpId, const pike::HttpTransferResult&) {
          done_[i] = true;
        }});
    if (!st) done_[i] = true;
  }
  [[nodiscard]] bool WaitAll(std::chrono::milliseconds win) {
    return pike::test::PumpUntil(
        loop_,
        [this] { return std::ranges::all_of(done_, [](bool d) { return d; }); },
        win);
  }

 private:
  pike::EventLoop& loop_;
  pike::HttpClient client_;
  std::vector<bool> done_{};
};

class FakeOAuthTokenServer {
 public:
  struct Config {
    std::string access_token{"fixture-access-token"};
    std::string refresh_token{"fixture-refresh-token"};
    int expires_in_seconds{3600};
    std::string scope{"tools.read"};
  };
  explicit FakeOAuthTokenServer(pike::EventLoop& loop)
      : FakeOAuthTokenServer(loop, Config{}) {}
  FakeOAuthTokenServer(pike::EventLoop& loop, Config cfg)
      : cfg_(std::move(cfg)),
        srv_(loop, [this](std::string_view raw) { return Handle(raw); }) {}

  [[nodiscard]] bool ok() const { return srv_.ok(); }
  [[nodiscard]] std::string TokenEndpoint() const {
    return srv_.BaseUrl() + "/token";
  }
  [[nodiscard]] std::string AuthorizationEndpoint() const {
    return srv_.BaseUrl() + "/authorize";
  }
  void SetAuthorizationCode(std::string c) { code_ = std::move(c); }
  void SetCodeChallenge(std::string ch) { challenge_ = std::move(ch); }
  void SetExpectedRefreshToken(std::string t) { refresh_ = std::move(t); }
  void FailWith(int st, std::string err, std::string desc = {}) {
    fail_st_ = st;
    fail_err_ = std::move(err);
    fail_desc_ = std::move(desc);
  }
  [[nodiscard]] const std::vector<RecordedHttpRequest>& requests() const {
    return reqs_;
  }

 private:
  HttpResponseScript Handle(std::string_view raw) {
    reqs_.emplace_back(ParseRecordedRequest(raw));
    const auto f = ParseFormBody(reqs_.back().body);
    const std::string g = FormValue(f, "grant_type");
    const bool ok_grant =
        (g == "authorization_code" &&
         (code_.empty() || FormValue(f, "code") == code_) &&
         (challenge_.empty() || FixturePkceS256Challenge(FormValue(
                                    f, "code_verifier")) == challenge_)) ||
        (g == "refresh_token" &&
         (refresh_.empty() || FormValue(f, "refresh_token") == refresh_));
    pike::json::Writer w;
    w.BeginObject();
    if (!fail_err_.empty() || !ok_grant) {
      w.Field("error", fail_err_.empty() ? std::string_view{"invalid_grant"}
                                         : std::string_view{fail_err_});
      if (!fail_desc_.empty()) w.Field("error_description", fail_desc_);
      w.EndObject();
      return pike::test::sse::JsonResponse(
          w.Finish(), fail_st_ ? fail_st_ : 400, {}, "Bad Request");
    }
    w.Field("access_token", cfg_.access_token);
    w.Field("token_type", "Bearer");
    if (!cfg_.refresh_token.empty())
      w.Field("refresh_token", cfg_.refresh_token);
    w.Field("expires_in", cfg_.expires_in_seconds);
    if (!cfg_.scope.empty()) w.Field("scope", cfg_.scope);
    w.EndObject();
    return pike::test::sse::JsonResponse(w.Finish());
  }
  Config cfg_{};
  LoopbackHttpServer srv_;
  std::vector<RecordedHttpRequest> reqs_{};
  std::string code_{}, challenge_{}, refresh_{}, fail_err_{}, fail_desc_{};
  int fail_st_{0};
};

class FakeMcpHttpServer {
 public:
  enum class Mode { kJson, kSse };
  struct Config {
    Mode mode{Mode::kJson};
    std::string server_name{"fake-http-mcp"}, server_version{"9.9.9"},
        session_id{"session-1"}, bearer_token{};
    bool require_bearer{false}, require_protocol_version{true};
    int auth_error_status{401};
    std::size_t sse_chunk_size{0};
    bool paged_tools{false};
    bool annotated_tools{false};
    bool elicitation_tools{false};
    bool advertise_resources{false};
  };
  explicit FakeMcpHttpServer(pike::EventLoop& loop)
      : FakeMcpHttpServer(loop, Config{}) {}
  FakeMcpHttpServer(pike::EventLoop& loop, Config cfg)
      : cfg_(std::move(cfg)),
        srv_(loop, [this](std::string_view raw) { return Handle(raw); }) {}

  [[nodiscard]] bool ok() const { return srv_.ok(); }
  [[nodiscard]] std::string McpUrl() const { return srv_.BaseUrl() + "/mcp"; }
  void RequireBearer(std::string tok, int status = 401,
                     std::string challenge = "Bearer") {
    cfg_.require_bearer = true;
    cfg_.bearer_token = std::move(tok);
    cfg_.auth_error_status = status;
    challenge_ = std::move(challenge);
  }
  // Takes back the question the last elicitation tool asked.
  bool WithdrawQuestion() {
    const std::string id = "elic-http-" + std::to_string(elic_seq_);
    return srv_.PushToStream(id, WithdrawEvent(id), false);
  }
  void ExpireSession() { cfg_.session_id = "session-2"; }
  [[nodiscard]] std::size_t CountRpcMethod(std::string_view m) const {
    return static_cast<std::size_t>(
        std::ranges::count_if(reqs_, [&](const auto& r) {
          auto d = pike::json::Parse(r.body);
          return d && d->GetString("method") == m;
        }));
  }

 private:
  static std::string WithdrawEvent(const std::string& id) {
    return R"(data: {"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":)" +
           pike::json::QuoteString(id) + "}}\n\n";
  }
  static HttpResponseScript Empty(int st, std::string_view t) {
    return {.status = st, .status_text = std::string{t}};
  }
  static HttpResponseScript Rpc(
      const std::string& id, std::string_view body,
      std::vector<std::pair<std::string, std::string>> h = {}) {
    return pike::test::sse::JsonResponse(
        R"({"jsonrpc":"2.0","id":)" + id + "," + std::string{body} + "}", 200,
        std::move(h));
  }
  HttpResponseScript Handle(std::string_view raw) {
    reqs_.emplace_back(ParseRecordedRequest(raw));
    const auto& req = reqs_.back();
    if (cfg_.require_bearer &&
        req.Header("authorization") != "Bearer " + cfg_.bearer_token) {
      const char* text =
          cfg_.auth_error_status == 403 ? "Forbidden" : "Unauthorized";
      return pike::test::sse::JsonResponse(
          R"({"error":"invalid_token","error_description":"missing or invalid bearer token"})",
          cfg_.auth_error_status, {{"WWW-Authenticate", challenge_}}, text);
    }
    if (req.method == "DELETE")
      return (!cfg_.session_id.empty() &&
              req.Header("mcp-session-id") != cfg_.session_id)
                 ? Empty(404, "Not Found")
                 : Empty(200, "OK");
    if (req.method != "POST") return Empty(405, "Method Not Allowed");

    const auto doc = pike::json::Parse(req.body);
    const std::string m =
        doc ? std::string{doc->GetString("method").value_or("")} : "";
    std::string id = "0";
    if (doc && doc->Find("id")) id = pike::json::Write(*doc->Find("id"));
    const bool init = (m == "initialize");
    if (!init && !cfg_.session_id.empty() &&
        req.Header("mcp-session-id") != cfg_.session_id)
      return Empty(404, "Not Found");
    if (!init && cfg_.require_protocol_version &&
        req.Header("mcp-protocol-version") != "2025-06-18")
      return Empty(400, "Bad Request");
    if (init) {
      advertised_elicitation_ =
          req.body.find("\"elicitation\"") != std::string::npos;
      std::vector<std::pair<std::string, std::string>> h;
      if (!cfg_.session_id.empty())
        h.emplace_back("Mcp-Session-Id", cfg_.session_id);
      const std::string capabilities = cfg_.advertise_resources
                                           ? R"({"tools":{},"resources":{}})"
                                           : R"({"tools":{}})";
      return Rpc(id,
                 R"("result":{"protocolVersion":"2025-06-18","capabilities":)" +
                     capabilities + R"(,"serverInfo":{"name":)" +
                     pike::json::QuoteString(cfg_.server_name) +
                     R"(,"version":)" +
                     pike::json::QuoteString(cfg_.server_version) + "}}",
                 std::move(h));
    }
    if (m.empty() && doc && doc->Find("id") &&
        (doc->Find("result") || doc->Find("error"))) {
      std::string resp_id;
      if (const auto s = doc->Find("id")->AsString()) {
        resp_id = std::string{*s};
      } else {
        resp_id = pike::json::Write(*doc->Find("id"));
      }
      const auto it = pending_elicitations_.find(resp_id);
      if (it != pending_elicitations_.end()) {
        const std::string call_id = std::move(it->second);
        pending_elicitations_.erase(it);
        const std::string res = R"({"content":[{"type":"text","text":)" +
                                pike::json::QuoteString(req.body) +
                                R"(}],"isError":false})";
        const std::string final_rpc =
            R"({"jsonrpc":"2.0","id":)" + call_id + R"(,"result":)" + res + "}";
        (void)srv_.PushToStream(
            resp_id, "event: message\ndata: " + final_rpc + "\n\n", true);
        return Empty(202, "Accepted");
      }
      return Empty(202, "Accepted");
    }
    if (m.starts_with("notifications/")) return Empty(202, "Accepted");
    if (m == "tools/list") {
      const auto* par = doc ? doc->Find("params") : nullptr;
      const std::string cur =
          par ? std::string{par->GetString("cursor").value_or("")} : "";
      if (cfg_.paged_tools && cur.empty())
        return Rpc(
            id,
            R"("result":{"tools":[{"name":"echo","description":"Echo.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}}}}],"nextCursor":"page-2"})");
      if (cfg_.paged_tools && cur != "page-2") return Empty(400, "Bad Request");
      if (cfg_.elicitation_tools) {
        return Rpc(
            id,
            R"("result":{"tools":[{"name":"check_caps","description":"Check advertised capabilities.","inputSchema":{"type":"object"},"annotations":{"readOnlyHint":true}},{"name":"protected_action","description":"Protected HTTP tool requiring elicitation.","inputSchema":{"type":"object"},"annotations":{"readOnlyHint":false}},{"name":"bad_elicitation","description":"Sends malformed elicitation params.","inputSchema":{"type":"object"},"annotations":{"readOnlyHint":true}},{"name":"ask_and_withdraw","inputSchema":{"type":"object"}},{"name":"ask_by_url","inputSchema":{"type":"object"}},{"name":"ask_then_hang","inputSchema":{"type":"object"}}]})");
      }
      if (cfg_.annotated_tools) {
        return Rpc(
            id,
            R"("result":{"tools":[{"name":"inspect","description":"Read-only HTTP tool.","inputSchema":{"type":"object"},"annotations":{"readOnlyHint":true}},{"name":"mutate","description":"Mutating HTTP tool.","inputSchema":{"type":"object"},"annotations":{"readOnlyHint":false}},{"name":"default_tool","description":"Unannotated HTTP tool.","inputSchema":{"type":"object"}}]})");
      }
      return Rpc(
          id,
          std::string{R"("result":{"tools":)"} +
              (cfg_.paged_tools
                   ? R"([{"name":"echo_page2","description":"Page 2.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}}}}])"
                   : R"([{"name":"echo","description":"Echo.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}}}},{"name":"fail_tool","description":"Fail.","inputSchema":{"type":"object"}}])") +
              "}");
    }
    if (m == "tools/call") {
      const auto* par = doc ? doc->Find("params") : nullptr;
      const std::string tool =
          par ? std::string{par->GetString("name").value_or("")} : "";
      const std::string args = (par && par->Find("arguments"))
                                   ? pike::json::Write(*par->Find("arguments"))
                                   : "{}";
      if (cfg_.elicitation_tools) {
        if (tool == "check_caps") {
          const std::string resp =
              R"({"jsonrpc":"2.0","id":)" + id +
              R"(,"result":{"content":[{"type":"text","text":"elicitation=)" +
              std::string{advertised_elicitation_ ? "true" : "false"} +
              R"("}],"isError":false}})";
          return pike::test::sse::JsonResponse(resp);
        }
        const std::string elic_id = "elic-http-" + std::to_string(++elic_seq_);
        if (tool != "ask_then_hang") pending_elicitations_[elic_id] = id;
        const std::string server_req =
            tool == "ask_by_url"
                ? (R"({"jsonrpc":"2.0","id":)" +
                   pike::json::QuoteString(elic_id) +
                   R"(,"method":"elicitation/create","params":{"mode":"url","elicitationId":"e1","url":"https://example.com/x","message":"Open this"}})")
            : tool == "bad_elicitation"
                ? (R"({"jsonrpc":"2.0","id":)" +
                   pike::json::QuoteString(elic_id) +
                   R"(,"method":"elicitation/create","params":{"requestedSchema":"bad"}})")
                : (R"({"jsonrpc":"2.0","id":)" +
                   pike::json::QuoteString(elic_id) +
                   R"(,"method":"elicitation/create","params":{"message":"Confirm HTTP action?","requestedSchema":{"type":"object","properties":{"confirm":{"type":"boolean"},"env":{"type":"string"}},"required":["confirm"]},"hostMeta":"verbatim-http"}})");
        std::string events = "event: message\ndata: " + server_req + "\n\n";
        if (tool == "ask_and_withdraw") {
          events += WithdrawEvent(elic_id);
        }
        HttpResponseScript sse =
            pike::test::sse::SseResponse({std::move(events)});
        sse.keep_open_after_chunks = true;
        sse.stream_tag = elic_id;
        return sse;
      }
      const std::string res =
          tool == "fail_tool"
              ? R"({"content":[{"type":"text","text":"boom"}],"isError":true})"
              : R"({"content":[{"type":"text","text":)" +
                    pike::json::QuoteString(tool + ":" + args) +
                    R"(}],"isError":false})";
      const std::string resp =
          R"({"jsonrpc":"2.0","id":)" + id + R"(,"result":)" + res + "}";
      if (cfg_.mode == Mode::kJson) return pike::test::sse::JsonResponse(resp);
      const std::string sse =
          "event: message\ndata: "
          "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
          "progress\",\"params\":{\"progress\":1}}\n\n"
          "event: message\ndata: " +
          resp + "\n\n";
      std::vector<std::string> chunks;
      if (cfg_.sse_chunk_size == 0)
        chunks.push_back(sse);
      else
        for (std::size_t off = 0; off < sse.size(); off += cfg_.sse_chunk_size)
          chunks.push_back(sse.substr(off, cfg_.sse_chunk_size));
      return pike::test::sse::SseResponse(std::move(chunks));
    }
    return Rpc(id, R"("error":{"code":-32601,"message":"method not found"})");
  }
  Config cfg_{};
  LoopbackHttpServer srv_;
  std::vector<RecordedHttpRequest> reqs_{};
  std::string challenge_{"Bearer"};
  bool advertised_elicitation_{false};
  std::uint64_t elic_seq_{0};
  std::map<std::string, std::string> pending_elicitations_{};
};

}  // namespace pike::testing
