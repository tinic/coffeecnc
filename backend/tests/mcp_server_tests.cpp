#include "mcp_server.hpp"

#include "viewer_boost.hpp"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <iostream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using net::ip::tcp;
using Json = nlohmann::json;
using coffeecnc::LocalizedReason;
using coffeecnc::McpServer;
using coffeecnc::Outcome;
using coffeecnc::PanelRecord;
using namespace std::chrono_literals;

int checks = 0;
void require(bool condition, const std::string& why) {
  ++checks;
  if (!condition)
    throw std::runtime_error(why);
}

struct Reply {
  http::status status;
  std::string body;
};

auto post(std::uint16_t port, const std::string& body, const std::string& origin = {},
          http::verb method = http::verb::post) -> Reply {
  net::io_context io;
  tcp::socket socket(io);
  socket.connect({net::ip::address_v4::loopback(), port});
  http::request<http::string_body> request{method, "/mcp", 11};
  request.set(http::field::host, std::format("127.0.0.1:{}", port));
  request.set(http::field::content_type, "application/json");
  request.set(http::field::accept, "application/json, text/event-stream");
  if (!origin.empty())
    request.set(http::field::origin, origin);
  request.body() = body;
  request.prepare_payload();
  http::write(socket, request);
  beast::flat_buffer buffer;
  http::response<http::string_body> response;
  http::read(socket, buffer, response);
  return {response.result(), response.body()};
}

auto rpc(std::uint16_t port, int id, std::string_view method, const Json& params = Json::object())
    -> Json {
  const auto reply = post(
      port, Json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}}.dump());
  require(reply.status == http::status::ok, std::format("{} answered with HTTP 200", method));
  return Json::parse(reply.body);
}

// A tools/call: the result's text, parsed as JSON when it is.
auto call(std::uint16_t port, int id, std::string_view tool, const Json& arguments,
          bool* error = nullptr) -> Json {
  const auto answer = rpc(port, id, "tools/call", {{"name", tool}, {"arguments", arguments}});
  const auto& result = answer.at("result");
  if (error != nullptr)
    *error = result.at("isError").get<bool>();
  const auto text = result.at("content").at(0).at("text").get<std::string>();
  auto parsed = Json::parse(text, nullptr, false);
  return parsed.is_discarded() ? Json(text) : parsed;
}

auto result_for(const Json& request, std::string_view outcome, std::string_view reason = "")
    -> std::string {
  return Json{{"type", "result"},
              {"id", request.at("id")},
              {"outcome", outcome},
              {"reason", reason}}
      .dump();
}

} // namespace

auto main() -> int {
  try {
    std::mutex mutex;
    std::vector<Json> submitted;
    std::vector<std::string> told;
    McpServer* server = nullptr;
    std::thread late;
    McpServer::Hooks hooks;
    hooks.submit = [&](std::string_view json, std::string_view description)
        -> std::expected<Outcome, std::string> {
      auto request = Json::parse(json);
      {
        const std::scoped_lock lock{mutex};
        submitted.push_back(request);
        told.emplace_back(description);
      }
      Outcome outcome;
      const auto type = request.at("type").get<std::string>();
      if (type == "abort") {
        outcome.agent.push_back(result_for(request, "accepted"));
      } else if (type == "list_directory") {
        // As the worker does it: later, on another thread, what it produced before the result.
        late = std::thread([&server, request] {
          std::this_thread::sleep_for(50ms);
          const std::vector<std::string> messages{R"({"type":"directory","entries":[]})",
                                                  result_for(request, "accepted")};
          server->deliver(messages);
        });
      } else if (type == "run") {
        outcome.agent.push_back(result_for(request, "rejected", "Not homed."));
      }
      // Anything else never gets a result.
      return outcome;
    };
    std::vector<std::string> uploads;
    hooks.upload = [&](std::string_view name, std::string_view text,
                       bool) -> std::expected<void, LocalizedReason> {
      uploads.push_back(std::format("{}:{}", name, text));
      return {};
    };
    McpServer mcp(0, std::move(hooks));
    server = &mcp;
    const auto port = mcp.port();
    require(port != 0, "An ephemeral port is bound");

    auto answer = rpc(port, 1, "initialize",
                      {{"protocolVersion", "2025-03-26"},
                       {"capabilities", Json::object()},
                       {"clientInfo", {{"name", "test"}, {"version", "0"}}}});
    require(answer.at("result").at("protocolVersion") == "2025-03-26" &&
                answer.at("result").at("serverInfo").at("name") == "coffeecnc" &&
                answer.at("result").contains("instructions"),
            "initialize answers with a supported version, server info and instructions");
    require(post(port, R"({"jsonrpc":"2.0","method":"notifications/initialized"})").status ==
                http::status::accepted,
            "A notification is acknowledged with 202");
    require(rpc(port, 2, "ping").at("result") == Json::object(), "ping");
    require(rpc(port, 3, "no/such").at("error").at("code") == -32601, "Unknown methods");

    const auto tools = rpc(port, 4, "tools/list").at("result").at("tools");
    std::vector<std::string> names;
    std::ranges::transform(tools, std::back_inserter(names), [](const Json& tool) -> std::string {
      return tool.at("name").get<std::string>();
    });
    for (const auto* name : {"machine_status", "messages", "command", "protocol_reference",
                             "read_program", "upload_program"})
      require(std::ranges::find(names, name) != names.end(), std::format("Tool {}", name));

    bool error = true;
    auto reply = call(port, 5, "command", {{"command", {{"type", "abort"}}}}, &error);
    require(!error && reply.at("result").at("outcome") == "accepted",
            "An immediate result is returned");
    reply = call(port, 6, "command", {{"command", {{"type", "run"}, {"id", 99}}}}, &error);
    require(error && reply.at("result").at("reason") == "Not homed.",
            "A rejection is an error result with its reason");
    reply = call(port, 7, "command", {{"command", {{"type", "list_directory"}, {"path", nullptr}}}},
                 &error);
    require(!error && reply.at("result").at("outcome") == "accepted" &&
                reply.at("produced").at(0).at("type") == "directory",
            "A queued result arrives with what came before it");
    reply = call(port, 8, "command",
                 {{"command", {{"type", "mdi"}, {"text", "G0 X1"}}}, {"timeout_seconds", 1}},
                 &error);
    require(error && reply.at("outcome") == "pending", "No result within the wait: pending");
    {
      const std::scoped_lock lock{mutex};
      require(submitted.size() == 4, "Four commands submitted");
      for (std::size_t i = 1; i < submitted.size(); ++i)
        require(submitted[i].at("id").get<long long>() > submitted[i - 1].at("id").get<long long>(),
                "The server numbers the agent's requests in order");
      require(submitted[1].at("id") != 99 && told[1] == R"({"type":"run"})",
              "The agent's own id is replaced, and the operator is told the command without it");
    }
    reply = call(port, 9, "command", {{"command", "run"}}, &error);
    require(error, "A command must be an object");

    const std::vector<std::string> published{R"({"type":"status","machine":"on"})",
                                             R"({"type":"message","text":"Hello"})"};
    const std::vector<PanelRecord> records{PanelRecord::status, PanelRecord::message};
    mcp.publish(published, records);
    reply = call(port, 10, "machine_status", Json::object(), &error);
    require(!error && reply.at("status").at("machine") == "on", "machine_status has the status");
    const std::vector<std::string> posted{R"({"type":"message","text":"Second"})",
                                          R"({"type":"result","id":3})"};
    mcp.notifications(posted);
    reply = call(port, 11, "messages", Json::object());
    require(reply.at("messages").size() == 2 && reply.at("next") == 2,
            "Operator messages are kept, results of the panel are not");
    reply = call(port, 12, "messages", {{"since", 1}});
    require(reply.at("messages").size() == 1 && reply.at("messages").at(0).at("text") == "Second",
            "since returns only newer messages");

    reply = call(port, 13, "upload_program", {{"name", "a.ngc"}, {"text", "M2\n"}}, &error);
    require(!error && uploads == std::vector<std::string>{"a.ngc:M2\n"}, "Uploads are written");
    reply = call(port, 14, "protocol_reference", Json::object(), &error);
    require(!error && reply.is_array() && reply.at(0).at("type") == "ready",
            "The protocol reference is the command fixture");

    const auto initialize = R"({"jsonrpc":"2.0","id":1,"method":"ping"})";
    require(post(port, initialize, "http://evil.example").status == http::status::forbidden,
            "A web page of another origin is refused");
    require(post(port, initialize, std::format("http://127.0.0.1:{}", port)).status ==
                http::status::ok,
            "The server's own origin is allowed");
    require(post(port, initialize, {}, http::verb::get).status == http::status::method_not_allowed,
            "GET is not offered");

    // Stop answers a command that waits.
    std::atomic<bool> answered{};
    std::thread waiting([&] {
      bool failed = false;
      try {
        static_cast<void>(call(port, 20, "command",
                               {{"command", {{"type", "mdi"}, {"text", "G0"}}},
                                {"timeout_seconds", 60}},
                               &failed));
        answered = true;
      } catch (const std::exception&) {
        // The connection may be shut down before the answer is written.
        answered = true;
      }
    });
    std::this_thread::sleep_for(200ms);
    const auto stopping = std::chrono::steady_clock::now();
    mcp.stop();
    waiting.join();
    require(answered && std::chrono::steady_clock::now() - stopping < 5s,
            "stop() ends a waiting command at once");
    if (late.joinable())
      late.join();
    std::cout << checks << " MCP server checks passed\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "Check " << checks << " failed: " << error.what() << '\n';
    return 1;
  }
}
