#include "mcp_server.hpp"

#include "viewer_boost.hpp"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <deque>
#include <iterator>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace coffeecnc {
namespace {

namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using net::ip::tcp;
using Json = nlohmann::json;
using namespace std::chrono_literals;

constexpr std::string_view endpoint = "/mcp";
constexpr std::size_t max_body = 32uz * 1024 * 1024;
constexpr std::size_t max_notes = 500;
constexpr std::size_t max_program_bytes = 2uz * 1024 * 1024;
constexpr auto idle_timeout = 120s;
constexpr auto default_wait = 30s;
constexpr auto longest_wait = 600s;
constexpr std::array protocol_versions{"2025-06-18", "2025-03-26", "2024-11-05"};
constexpr std::size_t record_count = static_cast<std::size_t>(PanelRecord::message);

// The command examples of protocol/fixtures/commands.json, embedded at build time.
constexpr std::string_view command_examples =
#include "mcp_command_examples.inc"
    ;

constexpr std::string_view instructions = R"(CoffeeCNC operator panel of a LinuxCNC milling machine.
These tools operate a real machine. Commands go through the same checks, queues and stop decisions as the panel's buttons: soft limits, homing, program checks, probe protection, the operator's E-stop.
Lengths are millimetres, feeds mm/min, spindle speed rpm, overrides factors (1 = 100 %).
Start with machine_status and protocol_reference. Operate with `command`, which takes one panel protocol command object without an id and returns its result: accepted, rejected (nothing was done, with the reason) or failed.
Typical run: set_machine on (after E-stop reset by the operator), home if needed, list_directory, open_program (path inside the program directory), run; pause, resume, abort. Jog with jog_step (incremental); held jogs are not available. MDI with `mdi` (one block per request).
A result is not the end of the motion: watch machine_status (interp state, positions, program line) until the machine is idle again.
The operator at the machine sees every command an agent sends as a message on the panel.)";

auto record_index(PanelRecord record) -> std::size_t { return static_cast<std::size_t>(record); }

auto tool(std::string_view name, std::string_view description, Json schema) -> Json {
  return {{"name", name}, {"description", description}, {"inputSchema", std::move(schema)}};
}

auto object_schema(Json properties = Json::object(), Json required = Json::array()) -> Json {
  return {{"type", "object"}, {"properties", std::move(properties)}, {"required", std::move(required)}};
}

auto tool_list(bool upload) -> Json {
  Json tools = Json::array();
  tools.push_back(tool("machine_status",
                       "The machine as the panel sees it now: the latest status (machine and "
                       "E-stop state, mode, interpreter, axes with positions and homing, "
                       "spindle, program and line), the hello (capabilities and limits), the "
                       "work offsets and the tool table.",
                       object_schema()));
  tools.push_back(tool("messages",
                       "Operator messages (information and errors from CoffeeCNC and LinuxCNC), "
                       "oldest first. Pass `since` with the `next` of the last call to get only "
                       "new ones.",
                       object_schema({{"since", {{"type", "integer"}, {"minimum", 0}}}})));
  tools.push_back(tool(
      "command",
      "Send one panel protocol command and wait for its result. `command` is the command object "
      "without `id`, for example {\"type\":\"jog_step\",\"axis\":\"x\",\"distance\":1,"
      "\"velocity\":600} or {\"type\":\"open_program\",\"path\":\"/home/cnc/nc_files/a.ngc\"}. "
      "See protocol_reference for every command. Returns the result (`outcome` accepted, "
      "rejected or failed, and `reason`) and any messages that came with it.",
      object_schema({{"command", {{"type", "object"}, {"description", "The command, with `type`."}}},
                     {"timeout_seconds",
                      {{"type", "number"},
                       {"minimum", 1},
                       {"maximum", 600},
                       {"description", "How long to wait for the result; default 30."}}}},
                    Json::array({"command"}))));
  tools.push_back(tool("protocol_reference",
                       "Example of every panel protocol command, as the panel sends them (each "
                       "with an `id`, which `command` adds itself).",
                       object_schema()));
  tools.push_back(tool("read_program",
                       "The program LinuxCNC has open: its file name, revision and text.",
                       object_schema()));
  if (upload)
    tools.push_back(tool(
        "upload_program",
        "Write a G-code program into the program directory. Open it with the open_program "
        "command afterwards.",
        object_schema({{"name", {{"type", "string"}, {"description", "File name, such as part.ngc."}}},
                       {"text", {{"type", "string"}, {"description", "The program."}}},
                       {"replace",
                        {{"type", "boolean"},
                         {"description", "Replace a file of that name; default false."}}}},
                      Json::array({"name", "text"}))));
  return tools;
}

auto text_content(std::string text, bool error = false) -> Json {
  return {{"content", Json::array({{{"type", "text"}, {"text", std::move(text)}}})},
          {"isError", error}};
}

auto rpc_result(const Json& id, Json result) -> Json {
  return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

auto rpc_error(const Json& id, int code, std::string_view message) -> Json {
  return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

// The authority of an origin such as "http://host:8789", lowercase.
auto origin_authority(std::string_view origin) -> std::string {
  const auto scheme = origin.find("://");
  std::string_view rest = scheme == std::string_view::npos ? origin : origin.substr(scheme + 3);
  rest = rest.substr(0, rest.find('/'));
  std::string out(rest);
  std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

auto lowercase(std::string_view text) -> std::string {
  std::string out(text);
  std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

} // namespace

struct McpServer::Impl {
  Hooks hooks;
  int listen_fd{-1};
  int wake_fd{-1};
  std::uint16_t bound_port{};
  std::thread acceptor;

  struct Connection {
    int fd{-1};
    std::thread thread;
    std::atomic<bool> done{};
  };

  std::mutex mutex;
  std::condition_variable changed;
  bool stopping{};
  std::list<Connection> connections;
  std::array<std::string, record_count> records{};
  std::deque<std::pair<std::uint64_t, std::string>> notes;
  std::uint64_t note_sequence{};
  RequestId next_id{1};
  struct Pending {
    std::vector<std::string> produced;
    std::optional<std::string> result;
  };
  std::map<RequestId, Pending> pending;

  void open(std::uint16_t port);
  void accept_loop();
  void serve(Connection& connection);
  auto handle(const http::request<http::string_body>& request) -> http::response<http::string_body>;
  auto rpc(const Json& message) -> std::optional<Json>;
  auto call(const std::string& name, const Json& arguments) -> Json;
  auto status() -> Json;
  auto messages(std::uint64_t since) -> Json;
  auto command(Json command, std::chrono::milliseconds wait) -> Json;
  auto read_program() -> Json;
  auto upload(const Json& arguments) -> Json;
  void note(const std::string& message);
  void receive(std::span<const std::string> messages);
};

void McpServer::Impl::open(std::uint16_t port) {
  wake_fd = ::eventfd(0, EFD_CLOEXEC);
  if (wake_fd < 0)
    throw std::runtime_error("eventfd failed");
  listen_fd = ::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (listen_fd >= 0) {
    const int off = 0;
    const int on = 1;
    ::setsockopt(listen_fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    sockaddr_in6 address{};
    address.sin6_family = AF_INET6;
    address.sin6_addr = in6addr_any;
    address.sin6_port = htons(port);
    if (::bind(listen_fd, reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
      ::close(listen_fd);
      listen_fd = -1;
    }
  }
  if (listen_fd < 0) {
    listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0)
      throw std::runtime_error("socket failed");
    const int on = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    if (::bind(listen_fd, reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
      const int error = errno;
      ::close(listen_fd);
      listen_fd = -1;
      throw std::runtime_error(std::string("cannot listen on the port: ") + std::strerror(error));
    }
  }
  if (::listen(listen_fd, 16) != 0)
    throw std::runtime_error("listen failed");
  sockaddr_storage bound{};
  socklen_t length = sizeof bound;
  ::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&bound), &length);
  bound_port = bound.ss_family == AF_INET6
                   ? ntohs(reinterpret_cast<const sockaddr_in6*>(&bound)->sin6_port)
                   : ntohs(reinterpret_cast<const sockaddr_in*>(&bound)->sin_port);
}

void McpServer::Impl::accept_loop() {
  while (true) {
    std::array<pollfd, 2> fds{{{listen_fd, POLLIN, 0}, {wake_fd, POLLIN, 0}}};
    if (::poll(fds.data(), fds.size(), 1000) < 0 && errno != EINTR)
      return;
    {
      // Join the connections that ended.
      std::list<Connection> ended;
      {
        const std::scoped_lock lock{mutex};
        if (stopping)
          return;
        for (auto it = connections.begin(); it != connections.end();) {
          if (it->done.load()) {
            auto next = std::next(it);
            ended.splice(ended.end(), connections, it);
            it = next;
          } else {
            ++it;
          }
        }
      }
      for (auto& connection : ended)
        if (connection.thread.joinable())
          connection.thread.join();
    }
    if ((fds[0].revents & POLLIN) == 0)
      continue;
    const int fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0)
      continue;
    const timeval timeout{idle_timeout.count(), 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    const std::scoped_lock lock{mutex};
    if (stopping || connections.size() >= max_connections) {
      ::close(fd);
      continue;
    }
    auto& connection = connections.emplace_back();
    connection.fd = fd;
    connection.thread = std::thread([this, &connection] { serve(connection); });
  }
}

void McpServer::Impl::serve(Connection& connection) {
  net::io_context context;
  tcp::socket socket(context);
  boost::system::error_code error;
  sockaddr_storage local{};
  socklen_t length = sizeof local;
  ::getsockname(connection.fd, reinterpret_cast<sockaddr*>(&local), &length);
  std::ignore =
      socket.assign(local.ss_family == AF_INET6 ? tcp::v6() : tcp::v4(), connection.fd, error);
  const bool owned = !error;
  if (owned) {
    try {
      beast::flat_buffer buffer;
      while (true) {
        http::request_parser<http::string_body> parser;
        parser.body_limit(max_body);
        http::read(socket, buffer, parser, error);
        if (error)
          break;
        const auto request = parser.release();
        auto response = handle(request);
        response.keep_alive(request.keep_alive());
        response.prepare_payload();
        http::write(socket, response, error);
        if (error || !response.keep_alive())
          break;
      }
    } catch (const std::exception&) {
      // The connection ends; the server goes on.
      std::ignore = socket.shutdown(tcp::socket::shutdown_both, error);
    }
  }
  // Out of the registry before the descriptor is closed: stop() never shuts down a reused one.
  int fd = -1;
  {
    const std::scoped_lock lock{mutex};
    fd = std::exchange(connection.fd, -1);
  }
  if (owned)
    std::ignore = socket.close(error);
  else
    ::close(fd);
  connection.done = true;
}

auto McpServer::Impl::handle(const http::request<http::string_body>& request)
    -> http::response<http::string_body> {
  http::response<http::string_body> response{http::status::ok, request.version()};
  response.set(http::field::server, "coffeecnc");
  const auto reply = [&](http::status status, std::string body,
                         std::string_view type = "text/plain") -> http::response<http::string_body> {
    response.result(status);
    response.set(http::field::content_type, type);
    response.body() = std::move(body);
    return response;
  };
  const auto target = std::string_view(request.target().data(), request.target().size());
  if (target.substr(0, target.find('?')) != endpoint)
    return reply(http::status::not_found, "Not found. The MCP endpoint is /mcp.\n");
  // A browser names the page's origin; an MCP client names none. A page of another host must
  // not reach the machine (DNS rebinding included: the Host header then names this server).
  if (const auto origin = request.find(http::field::origin); origin != request.end()) {
    const auto host = request.find(http::field::host);
    if (host == request.end() ||
        origin_authority(std::string_view(origin->value().data(), origin->value().size())) !=
            lowercase(std::string_view(host->value().data(), host->value().size())))
      return reply(http::status::forbidden, "Requests from web pages of other origins are refused.\n");
  }
  if (request.method() != http::verb::post) {
    response.set(http::field::allow, "POST");
    return reply(http::status::method_not_allowed, "POST JSON-RPC messages to /mcp.\n");
  }
  Json message;
  try {
    message = Json::parse(request.body());
  } catch (const Json::exception&) {
    return reply(http::status::bad_request, rpc_error(nullptr, -32700, "Parse error").dump(),
                 "application/json");
  }
  if (!message.is_object())
    return reply(http::status::bad_request,
                 rpc_error(nullptr, -32600, "One JSON-RPC message per request").dump(),
                 "application/json");
  auto answer = rpc(message);
  if (!answer)
    return reply(http::status::accepted, "");
  return reply(http::status::ok, answer->dump(-1, ' ', false, Json::error_handler_t::replace),
               "application/json");
}

auto McpServer::Impl::rpc(const Json& message) -> std::optional<Json> {
  // Notifications and responses are acknowledged and need nothing.
  if (!message.contains("id") || !message.contains("method"))
    return std::nullopt;
  const auto& id = message["id"];
  const auto method = message["method"].is_string() ? message["method"].get<std::string>() : "";
  const auto params = message.value("params", Json::object());
  if (method == "initialize") {
    std::string version = protocol_versions.front();
    if (params.is_object() && params.contains("protocolVersion") &&
        params["protocolVersion"].is_string()) {
      const auto asked = params["protocolVersion"].get<std::string>();
      if (std::ranges::find(protocol_versions, asked) != protocol_versions.end())
        version = asked;
    }
    return rpc_result(id, {{"protocolVersion", version},
                           {"capabilities", {{"tools", {{"listChanged", false}}}}},
                           {"serverInfo", {{"name", "coffeecnc"}, {"version", "1"}}},
                           {"instructions", instructions}});
  }
  if (method == "ping")
    return rpc_result(id, Json::object());
  if (method == "tools/list")
    return rpc_result(id, {{"tools", tool_list(static_cast<bool>(hooks.upload))}});
  if (method == "tools/call") {
    if (!params.is_object() || !params.contains("name") || !params["name"].is_string())
      return rpc_error(id, -32602, "tools/call needs a name");
    const auto arguments = params.value("arguments", Json::object());
    return rpc_result(id, call(params["name"].get<std::string>(),
                               arguments.is_object() ? arguments : Json::object()));
  }
  return rpc_error(id, -32601, "Method not found");
}

auto McpServer::Impl::call(const std::string& name, const Json& arguments) -> Json {
  try {
    if (name == "machine_status")
      return text_content(status().dump(2));
    if (name == "messages") {
      const auto since = arguments.value("since", std::uint64_t{0});
      return text_content(messages(since).dump(2));
    }
    if (name == "command") {
      if (!arguments.contains("command") || !arguments["command"].is_object() ||
          !arguments["command"].contains("type"))
        return text_content("`command` must be an object with a `type`.", true);
      auto wait = std::chrono::milliseconds{default_wait};
      if (arguments.contains("timeout_seconds") && arguments["timeout_seconds"].is_number()) {
        const double seconds = std::clamp(arguments["timeout_seconds"].get<double>(), 1.0,
                                          static_cast<double>(longest_wait.count()));
        wait = std::chrono::milliseconds{static_cast<std::int64_t>(seconds * 1000)};
      }
      return command(arguments["command"], wait);
    }
    if (name == "protocol_reference")
      return text_content(std::string(command_examples));
    if (name == "read_program")
      return read_program();
    if (name == "upload_program" && hooks.upload)
      return upload(arguments);
    return text_content("Unknown tool: " + name, true);
  } catch (const std::exception& error) {
    return text_content(std::string("The tool failed: ") + error.what(), true);
  }
}

auto McpServer::Impl::status() -> Json {
  std::array<std::string, record_count> copy;
  {
    const std::scoped_lock lock{mutex};
    copy = records;
  }
  Json out = Json::object();
  const auto add = [&](std::string_view key, PanelRecord record) {
    const auto& text = copy[record_index(record)];
    out[key] = text.empty() ? Json(nullptr) : Json::parse(text, nullptr, false);
  };
  add("status", PanelRecord::status);
  add("hello", PanelRecord::hello);
  add("work_offsets", PanelRecord::work_offsets);
  add("tool_table", PanelRecord::tool_table);
  if (out["status"].is_null())
    out["note"] = "No status yet: the panel has not been fed since CoffeeCNC started.";
  return out;
}

auto McpServer::Impl::messages(std::uint64_t since) -> Json {
  const std::scoped_lock lock{mutex};
  Json list = Json::array();
  for (const auto& [sequence, text] : notes)
    if (sequence > since)
      list.push_back(Json::parse(text, nullptr, false));
  return {{"next", note_sequence}, {"messages", std::move(list)}};
}

auto McpServer::Impl::command(Json asked, std::chrono::milliseconds wait) -> Json {
  RequestId id{};
  {
    const std::scoped_lock lock{mutex};
    if (stopping)
      return text_content("CoffeeCNC is closing.", true);
    id = next_id++;
    pending.emplace(id, Pending{});
  }
  asked.erase("id");
  const auto description = asked.dump(-1, ' ', false, Json::error_handler_t::replace);
  asked["id"] = id;
  const auto forget = [&] {
    const std::scoped_lock lock{mutex};
    pending.erase(id);
  };
  if (!hooks.submit) {
    forget();
    return text_content("CoffeeCNC is starting: no controller yet.", true);
  }
  auto outcome = hooks.submit(asked.dump(), description);
  if (!outcome) {
    forget();
    return text_content(outcome.error(), true);
  }
  receive(outcome->agent);
  std::unique_lock lock{mutex};
  changed.wait_for(lock, wait, [&] { return stopping || pending[id].result.has_value(); });
  auto entry = std::move(pending[id]);
  pending.erase(id);
  lock.unlock();
  Json reply = Json::object();
  reply["command"] = asked;
  Json produced = Json::array();
  std::ranges::transform(entry.produced, std::back_inserter(produced),
                         [](const std::string& text) -> Json {
                           return Json::parse(text, nullptr, false);
                         });
  if (!produced.empty())
    reply["produced"] = std::move(produced);
  if (!entry.result) {
    reply["outcome"] = "pending";
    reply["note"] = "No result within the wait. The request may still be carried out: watch "
                    "machine_status and messages.";
    return text_content(reply.dump(2), true);
  }
  auto result = Json::parse(*entry.result, nullptr, false);
  const auto verdict = result.is_object() ? result.value("outcome", "") : "";
  reply["result"] = std::move(result);
  return text_content(reply.dump(2), verdict != "accepted");
}

auto McpServer::Impl::read_program() -> Json {
  std::string text;
  {
    const std::scoped_lock lock{mutex};
    text = records[record_index(PanelRecord::program)];
  }
  if (text.empty())
    return text_content("No program is open.");
  if (text.size() > max_program_bytes)
    return text_content("The program is larger than " + std::to_string(max_program_bytes) +
                            " bytes; it is not sent.",
                        true);
  return text_content(text);
}

auto McpServer::Impl::upload(const Json& arguments) -> Json {
  if (!arguments.contains("name") || !arguments["name"].is_string() || !arguments.contains("text") ||
      !arguments["text"].is_string())
    return text_content("`name` and `text` must be strings.", true);
  const bool replace = arguments.value("replace", false);
  const auto written = hooks.upload(arguments["name"].get<std::string>(),
                                    arguments["text"].get<std::string>(), replace);
  if (!written)
    return text_content(written.error().text, true);
  return text_content("Written. Open it with the open_program command; list_directory shows its "
                      "path.");
}

void McpServer::Impl::note(const std::string& message) {
  notes.emplace_back(++note_sequence, message);
  while (notes.size() > max_notes)
    notes.pop_front();
}

void McpServer::Impl::receive(std::span<const std::string> messages) {
  const std::scoped_lock lock{mutex};
  std::vector<std::string> before;
  for (const auto& text : messages) {
    const auto parsed = Json::parse(text, nullptr, false);
    if (parsed.is_object() && parsed.value("type", "") == "result" && parsed.contains("id") &&
        parsed["id"].is_number_integer()) {
      if (const auto it = pending.find(parsed["id"].get<RequestId>()); it != pending.end()) {
        it->second.produced = std::move(before);
        it->second.result = text;
      }
      before.clear();
    } else {
      before.push_back(text);
    }
  }
  changed.notify_all();
}

McpServer::McpServer(std::uint16_t port, Hooks hooks) : impl_(std::make_unique<Impl>()) {
  impl_->hooks = std::move(hooks);
  try {
    impl_->open(port);
  } catch (...) {
    if (impl_->listen_fd >= 0)
      ::close(impl_->listen_fd);
    if (impl_->wake_fd >= 0)
      ::close(impl_->wake_fd);
    throw;
  }
  impl_->acceptor = std::thread([impl = impl_.get()] { impl->accept_loop(); });
}

McpServer::~McpServer() {
  stop();
  if (impl_->listen_fd >= 0)
    ::close(impl_->listen_fd);
  if (impl_->wake_fd >= 0)
    ::close(impl_->wake_fd);
}

auto McpServer::port() const -> std::uint16_t { return impl_->bound_port; }

void McpServer::stop() {
  {
    const std::scoped_lock lock{impl_->mutex};
    if (impl_->stopping && !impl_->acceptor.joinable())
      return;
    impl_->stopping = true;
    for (auto& connection : impl_->connections)
      if (connection.fd >= 0)
        ::shutdown(connection.fd, SHUT_RDWR);
    impl_->changed.notify_all();
  }
  const std::uint64_t one = 1;
  static_cast<void>(::write(impl_->wake_fd, &one, sizeof one));
  if (impl_->acceptor.joinable())
    impl_->acceptor.join();
  for (auto& connection : impl_->connections)
    if (connection.thread.joinable())
      connection.thread.join();
}

void McpServer::publish(std::span<const std::string> messages,
                        std::span<const PanelRecord> records) noexcept {
  try {
    if (messages.size() != records.size())
      return;
    const std::scoped_lock lock{impl_->mutex};
    for (std::size_t i = 0; i < records.size(); ++i) {
      if (records[i] == PanelRecord::message)
        impl_->note(messages[i]);
      else if (records[i] != PanelRecord::offset_history && records[i] != PanelRecord::preview)
        impl_->records[record_index(records[i])] = messages[i];
    }
  } catch (const std::exception&) {
    return;
  }
}

void McpServer::notifications(std::span<const std::string> messages) noexcept {
  try {
    const std::scoped_lock lock{impl_->mutex};
    for (const auto& message : messages)
      if (message.find("\"type\":\"message\"") != std::string::npos)
        impl_->note(message);
  } catch (const std::exception&) {
    return;
  }
}

void McpServer::deliver(std::span<const std::string> messages) noexcept {
  try {
    impl_->receive(messages);
  } catch (const std::exception&) {
    return;
  }
}

} // namespace coffeecnc
