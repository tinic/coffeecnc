#ifndef COFFEECNC_MCP_SERVER_HPP
#define COFFEECNC_MCP_SERVER_HPP

#include <coffeecnc/app/session.hpp>
#include <coffeecnc/app/status_publisher.hpp>
#include <coffeecnc/core/message_key.hpp>

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace coffeecnc {

// A Model Context Protocol server (streamable HTTP transport, JSON responses only) for agents on
// the LAN. It has no authentication: whoever reaches the port operates the machine, through the
// agent lane of the session (Session::submit_agent) and so through the same policy, queues and
// stop decisions as the panel. Requests that carry an Origin header naming another host are
// refused, so that a web page in a browser cannot drive it.
//
// One thread accepts; each connection has a thread of its own, because a command waits for its
// result. At most max_connections at once.
class McpServer {
public:
  struct Hooks {
    // Runtime::submit_agent of the request (JSON with its id), and a notice of it for the
    // operator (the description: the command without its id).
    std::function<std::expected<Outcome, std::string>(std::string_view, std::string_view)> submit;
    // Writes a program into the program directory (name, text, replace); empty for none.
    std::function<std::expected<void, LocalizedReason>(std::string_view, std::string_view, bool)>
        upload;
  };
  static constexpr std::size_t max_connections = 8;

  McpServer(std::uint16_t port, Hooks hooks);
  ~McpServer();
  McpServer(const McpServer&) = delete;
  auto operator=(const McpServer&) -> McpServer& = delete;

  [[nodiscard]] auto port() const -> std::uint16_t;
  // Closes the port and every connection; a command waiting for its result is answered that
  // CoffeeCNC is closing. Joins the threads. Call before the runtime goes.
  void stop();

  // The publisher's batches, as the LAN screen gets them: the latest of each record is kept.
  void publish(std::span<const std::string> messages,
               std::span<const PanelRecord> records) noexcept;
  // What the worker posts to the page: operator messages are kept for the `messages` tool.
  void notifications(std::span<const std::string> messages) noexcept;
  // Outcome::agent of any outcome, on any thread. Must not block for long.
  void deliver(std::span<const std::string> messages) noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace coffeecnc

#endif
