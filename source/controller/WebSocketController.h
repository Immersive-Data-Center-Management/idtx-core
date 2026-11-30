/**
 * @file WebSocketController.h
 * @brief Crow websocket adapter for collaborative USD editing.
 *
 * Owns no session state; it delegates everything (existence check, client
 * registration, stage authoring) to SessionManager. Messages are encoded
 * with protobuf (idtxcore::BaseMessage) and exchanged as binary frames.
 *
 * Incoming updates are queued on the session and never processed on the
 * websocket thread. The resulting Ack is sent by the session's consumer; only
 * an update the session could not accept is answered here directly. For an
 * update rejected because the queue was full, a correction is requested so
 * the client learns the server state of the prim.
 */
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <condition_variable>
#include <mutex>
#include <thread>
#include "session/RuntimePresence.h"

#include <crow/http_request.h>
#include <crow/websocket.h>

#include <idtx/utils/Logger.h>

#include "session/SessionCommand.h"

namespace idtx
{
namespace session
{
class SessionManager;
struct Session;
} // namespace session
} // namespace idtx

class WebSocketController
{
    IDTX_LOG_CATEGORY("WebSocketController")

    /// Per-connection user data attached during the websocket handshake.
    struct WsUserData
    {
        std::string session_id;
        idtx::session::ConnectionId connection_id = 0;
        // Captured at accept time: querying the socket later throws once it
        // has been closed, e.g. inside the close handler.
        std::string remote_ip;
        /// JWT subject captured from the upgrade's authentication result.
        /// Empty for anonymous legacy connections; embedded admission requires
        /// a nonempty subject matching the membership owner.
        std::string principal;
        /// Embedded membership ID bound to @c connection_id during @c OnAccept.
        /// Empty for legacy connections. Included in the handshake and correlated
        /// replies, and used to remove runtime presence when the socket closes.
        std::string membership_id;
        /// Authentication token expiry as Unix seconds (UTC), captured at upgrade.
        /// When @c authenticated is true, @c OnMessage closes the socket once
        /// this time is reached. Defaults to 0 when no expiry was supplied.
        std::int64_t token_expiry = 0;
        /// Whether authentication succeeded at upgrade time. Enables token-expiry
        /// checks even for legacy sessions; required for embedded admission.
        /// Current embedded membership permissions are checked separately.
        bool authenticated = false;
        /// Whether the bound membership negotiated @c runtime_presence_v1 in a
        /// @c collaborative_runtime session. Gates presence handling and handshake
        /// metadata; current membership permissions still control access.
        bool presence_negotiated = false;
        /// End of the current one-second presence request window on the monotonic
        /// clock. Default construction starts the first window lazily in
        /// @c OnPresence; only the connection's message handler updates it.
        std::chrono::steady_clock::time_point presence_budget_reset{};
        /// Presence frames counted in the current window after mode, membership
        /// and size checks, but before JSON validation. Reset when the window
        /// rolls over; exceeding 60 closes the socket with @c presence_rate_limited.
        /// Only updated by the connection's message handler.
        unsigned presence_requests = 0;
        // The session this connection is attached to, set once attaching
        // succeeded. Detaching goes through it rather than the id, because
        // a deleted session is no longer found by id while it is still
        // being torn down and sending to its clients.
        std::weak_ptr<idtx::session::Session> session;
        // One correction request per prim this connection had an update of
        // rejected with queue_full, reused for every later rejection of the
        // same prim. Only touched by the connection's message handler, which
        // crow never runs concurrently for one connection.
        std::unordered_map<std::string, std::shared_ptr<idtx::session::PendingCorrection>> pending_corrections;
    };

  public:
    explicit WebSocketController(std::shared_ptr<idtx::session::SessionManager> manager);
    ~WebSocketController();

    bool OnAccept(const crow::request& req, void** userdata, const std::string& principal = {},
                  std::int64_t expires_at = 0, bool authenticated = false);
    void OnOpen(crow::websocket::connection& conn);
    void OnClose(crow::websocket::connection& conn, const std::string& reason, uint16_t code);
    void OnMessage(crow::websocket::connection& conn, const std::string& data, bool isBinary);

  private:
    void SubmitCorrection(WsUserData& ws_data, const std::string& prim_path);
    void OnPresence(crow::websocket::connection& conn, WsUserData& data, const std::string& payload);
    void BroadcastPresence(idtx::session::Session& session, const nlohmann::json& event);
    std::shared_ptr<idtx::session::RuntimePresence> PresenceFor(const std::string& session_id);
    void MaintainConnections();

    std::shared_ptr<idtx::session::SessionManager> m_manager_;

    // Source of connection ids, unique per controller.
    std::atomic<idtx::session::ConnectionId> m_next_connection_id_{1};
    std::mutex m_presence_mutex_;
    std::unordered_map<std::string, std::shared_ptr<idtx::session::RuntimePresence>> m_presence_;
    std::mutex m_maintenance_mutex_;
    std::condition_variable m_maintenance_wake_;
    bool m_stopping_ = false;
    std::thread m_maintenance_;
};
