#include "WebSocketController.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <set>
#include <nlohmann/json.hpp>
#include <utility>

#include <idtx/proto/base.pb.h>
#include <idtx/proto/transform.pb.h>
#include <idtx/proto/attribute.pb.h>

#include "session/Session.h"
#include "session/SessionManager.h"
#include "session/ApiSchemaDispatcher.h"

namespace
{

using SubmitStatus = idtx::session::SessionManager::SubmitStatus;

const char* RejectionReason(const SubmitStatus status)
{
    return status == SubmitStatus::QueueFull ? "queue_full" : "session_closing";
}

} // namespace

WebSocketController::WebSocketController(std::shared_ptr<idtx::session::SessionManager> manager)
    : m_manager_(std::move(manager))
{
    m_maintenance_ = std::thread([this] { MaintainConnections(); });
}

WebSocketController::~WebSocketController()
{
    {
        std::lock_guard lock(m_maintenance_mutex_);
        m_stopping_ = true;
    }
    m_maintenance_wake_.notify_all();
    if (m_maintenance_.joinable()) m_maintenance_.join();
}

bool WebSocketController::OnAccept(const crow::request& req, void** userdata, const std::string& principal,
                                   std::int64_t expires_at, bool authenticated)
{
    IDTX_LOG(IDTX_INFO, "WebSocket connection accept requested from {}.", req.remote_ip_address);

    char* sid_param = req.url_params.get("sid");
    if (!sid_param)
    {
        IDTX_LOG(IDTX_ERROR, "No session_id provided for ws connection. Reject.");
        return false;
    }

    std::string sid = sid_param;
    const auto session = m_manager_ ? m_manager_->Get(sid) : nullptr;
    if (!session)
    {
        IDTX_LOG(IDTX_ERROR, "Unknown session id '{}'. Reject ws connection.", sid);
        return false;
    }

    // Enforce single-editor semantics as early as possible: reject the WS
    // upgrade with an HTTP 4xx if this session is in SingleEdit mode and
    // already has an editor attached. Crow interprets a returned `false`
    // as a reject and closes the connection with an HTTP error.
    if (m_manager_->IsSingleEditBusy(sid))
    {
        IDTX_LOG(IDTX_WARN, "Rejecting ws upgrade: session {} is in single_edit mode and busy.", sid);
        return false;
    }

    const char* expected_mode = req.url_params.get("mode");
    if (expected_mode)
    {
        try
        {
            if (nlohmann::json(expected_mode).get<idtx::dto::SessionMode>() != session->mode) return false;
        }
        catch (...)
        {
            return false;
        }
    }
    const char* profile = req.url_params.get("profile");
    if (profile && std::string(profile) != (session->collaboration ? "embedded-v1" : "legacy")) return false;
    auto ws_data = std::make_unique<WsUserData>();
    ws_data->session_id = std::move(sid);
    ws_data->connection_id = m_next_connection_id_.fetch_add(1, std::memory_order_relaxed);
    ws_data->remote_ip = req.remote_ip_address;
    ws_data->principal = principal;
    ws_data->token_expiry = expires_at;
    ws_data->authenticated = authenticated;
    if (session->collaboration)
    {
        const char* membership = req.url_params.get("membership_id");
        // New contracts require explicit admission and expected stored mode.
        if (!authenticated || principal.empty() || !membership || !expected_mode) return false;
        std::string error;
        if (!session->collaboration->Bind(ws_data->connection_id, membership, principal, expires_at, error))
            return false;
        ws_data->membership_id = membership;
        ws_data->session = session;
        const auto member = session->collaboration->MembershipFor(ws_data->connection_id);
        ws_data->presence_negotiated = member && member->HasFeature("runtime_presence_v1") &&
                                       session->mode == idtx::dto::SessionMode::CollaborativeRuntime;
    }

    IDTX_LOG(IDTX_DEBUG, "Websocket accepted for session {}.", ws_data->session_id);
    *userdata = ws_data.release();
    return true;
}

void WebSocketController::OnOpen(crow::websocket::connection& conn)
{
    auto* ws_data = static_cast<WsUserData*>(conn.userdata());
    if (!ws_data || ws_data->session_id.empty())
    {
        conn.close("missing session id");
        IDTX_LOG(IDTX_WARN, "Unable to open Websocket: session id missing.");
        return;
    }

    auto session = m_manager_ ? m_manager_->Get(ws_data->session_id) : nullptr;
    if (!session)
    {
        conn.close("session no longer exists");
        IDTX_LOG(IDTX_WARN, "Session {} no longer exists at OnOpen.", ws_data->session_id);
        return;
    }
    if (session->collaboration && !session->collaboration->Authorize(ws_data->connection_id, "read"))
    {
        conn.close("membership_expired");
        return;
    }

    // Attach; honour the returned status. The SingleEditBusy branch is the
    // narrow race in which two upgrades slipped past OnAccept concurrently:
    // reject the second one at OnOpen by closing with a distinctive reason
    // so the client can react.
    auto attach_status = m_manager_->AttachClient(ws_data->session_id, ws_data->connection_id, &conn);
    if (attach_status == idtx::session::SessionManager::AttachStatus::SingleEditBusy)
    {
        conn.close("single_edit_busy");
        IDTX_LOG(IDTX_WARN, "Closing ws for session {} at OnOpen: single_edit_busy.", ws_data->session_id);
        return;
    }
    if (attach_status == idtx::session::SessionManager::AttachStatus::UnknownSession)
    {
        conn.close("session no longer exists");
        return;
    }
    ws_data->session = session;
    if (session->collaboration)
    {
        const auto member = session->collaboration->MembershipFor(ws_data->connection_id);
        if (!member)
        {
            conn.close("membership_expired");
            return;
        }
        nlohmann::json descriptor = {{"type", "collaboration.handshake"},
                                     {"session_id", session->id},
                                     {"mode", session->mode},
                                     {"profile", session->collaboration->profile},
                                     {"membership_id", member->id},
                                     {"client_id", member->client_id},
                                     {"features", member->features},
                                     {"permissions", member->permissions.ToJson()},
                                     {"participation", member->role},
                                     {"epoch", session->epoch},
                                     {"presence_required", member->role == "participant"}};
        if (ws_data->presence_negotiated)
        {
            descriptor["presence"] = idtx::session::RuntimePresence::Policy(session->collaboration->protected_root);
            descriptor["presence"]["participant_id"] = member->id;
            descriptor["presence"]["incarnation"] = ws_data->connection_id;
        }
        conn.send_text(descriptor.dump());
        if (ws_data->presence_negotiated && member->permissions.presence_read)
        {
            const auto presence = PresenceFor(session->id);
            BroadcastPresence(*session, presence->Expire());
            conn.send_text(presence->Roster().dump());
        }
    }

    // Send a Handshake so the client can fetch the initial state via REST.
    idtxcore::BaseMessage msg;
    msg.set_session_id(session->id);
    auto* hs = msg.mutable_handshake();
    hs->set_session_id(session->id);
    hs->set_usd_path(session->usd_file);
    hs->set_usd_uri(idtx::session::SessionManager::DownloadUri(session->usd_file));
    hs->set_mode(nlohmann::json(session->mode).get<std::string>());
    hs->set_profile(session->collaboration ? session->collaboration->profile : "legacy");
    if (session->collaboration)
    {
        hs->set_membership_id(ws_data->membership_id);
        hs->set_epoch(session->epoch);
        {
            std::lock_guard lock(session->persistence_mutex);
            hs->set_base_revision(session->content_revision);
        }
        if (const auto member = session->collaboration->MembershipFor(ws_data->connection_id))
            for (const auto& feature: member->features)
                hs->add_features(feature);
    }

    std::string payload;
    if (msg.SerializeToString(&payload))
    {
        conn.send_binary(payload);
    }
    else
    {
        IDTX_LOG(IDTX_ERROR, "Failed to serialize Handshake for session {}.", session->id);
    }

    // Late-joiner sync: queue a snapshot of the current server-side stage state
    // (all prims with authored session-layer overrides) followed by a
    // SnapshotComplete marker, so a client joining after edits, or reconnecting
    // after a drop or server restart, sees the live state rather than only the
    // stale REST file. A client that cannot get a snapshot is closed, since it
    // would otherwise edit against an unknown state.
    const auto join_status = m_manager_->SubmitJoinSnapshotCommand(ws_data->session_id, ws_data->connection_id);
    if (join_status != SubmitStatus::Accepted)
    {
        IDTX_LOG(IDTX_WARN, "Closing ws for session {}: join snapshot not accepted ({}).", session->id,
                 RejectionReason(join_status));
        conn.close(RejectionReason(join_status));
        return;
    }

    IDTX_LOG(IDTX_INFO, "WebSocket connection opened for session {} from {}.", session->id, ws_data->remote_ip);
}

void WebSocketController::OnClose(crow::websocket::connection& conn, const std::string& reason, uint16_t code)
{
    // Crow can invoke the close handler more than once for a connection, so
    // detach the user data before releasing it. This handler must not throw:
    // an exception here skips crow's own cleanup of the connection.
    std::unique_ptr<WsUserData> ws_data(static_cast<WsUserData*>(conn.userdata()));
    conn.userdata(nullptr);
    if (!ws_data) return;

    if (auto session = ws_data->session.lock(); session && m_manager_)
    {
        if (session->collaboration)
        {
            session->collaboration->Unbind(ws_data->connection_id);
            if (ws_data->presence_negotiated)
                BroadcastPresence(*session, PresenceFor(session->id)->Remove(ws_data->membership_id));
        }
        m_manager_->DetachClient(*session, ws_data->connection_id);
    }
    IDTX_LOG(IDTX_INFO, "WebSocket connection closed: {} (code={}, reason={}).", ws_data->remote_ip, code, reason);
}

void WebSocketController::OnMessage(crow::websocket::connection& conn, const std::string& data, bool isBinary)
{
    auto* ws_data = static_cast<WsUserData*>(conn.userdata());
    if (!ws_data || ws_data->session_id.empty() || !m_manager_) return;
    auto session = ws_data->session.lock();
    if (!session || !m_manager_->Exists(ws_data->session_id))
    {
        conn.close("session_closing");
        return;
    }
    if ((ws_data->authenticated && ws_data->token_expiry <= idtx::session::CollaborationContract::Now()) ||
        (session->collaboration && !session->collaboration->Authorize(ws_data->connection_id, "read")))
    {
        conn.close("membership_expired");
        return;
    }
    if (!isBinary)
    {
        OnPresence(conn, *ws_data, data);
        return;
    }
    if (data.size() > idtx::session::CollaborationContract::MaxFrameBytes)
    {
        conn.close("request_too_large");
        return;
    }

    idtxcore::BaseMessage msg;
    if (!msg.ParseFromString(data))
    {
        IDTX_LOG(IDTX_WARN, "Failed to parse BaseMessage on session {}.", ws_data->session_id);
        return;
    }
    if (msg.has_session_id() && msg.session_id() != ws_data->session_id)
    {
        conn.close("session_mismatch");
        return;
    }

    const auto transport_response = [&] {
        idtxcore::BaseMessage response;
        if (session->collaboration)
        {
            response.set_origin_membership_id(ws_data->membership_id);
            response.set_epoch(session->epoch);
        }
        return response;
    };
    switch (msg.message_case())
    {
    case idtxcore::BaseMessage::kXformUpdate: {
        // Hand the update over to the session's consumer. When accepted,
        // the consumer sends the Ack after applying it. This also doubles
        // as the "you saw your own action" signal in the TfNotice
        // broadcast model, because the listener suppresses the echo to the
        // origin. On a client update, server_seq is the update's base.
        const std::uint64_t request_id = msg.request_id();
        const std::uint64_t base_seq = msg.server_seq();
        std::unique_ptr<const idtxcore::TransformUpdate> update(msg.release_xform_update());
        // The update is gone once submitted; keep what a correction needs.
        const std::string prim_path = update ? update->prim_path() : std::string();
        const auto status = m_manager_->SubmitTransformCommand(ws_data->session_id, std::move(update),
                                                               ws_data->connection_id, request_id, base_seq);
        if (status == SubmitStatus::Accepted) break;

        // Not queued: answer right away so every update gets exactly one
        // Ack. server_seq stays 0 because no state was observed.
        auto ack_msg = transport_response();
        ack_msg.set_session_id(ws_data->session_id);
        ack_msg.set_request_id(request_id);
        auto* ack = ack_msg.mutable_ack();
        ack->set_ok(false);
        ack->set_error(RejectionReason(status));

        std::string payload;
        if (ack_msg.SerializeToString(&payload)) conn.send_binary(payload);

        // The update was valid but not applied, while the client already
        // shows it. A closing session needs no correction.
        if (status == SubmitStatus::QueueFull) SubmitCorrection(*ws_data, prim_path);
        break;
    }
    case idtxcore::BaseMessage::kHandshake:
        if (session->collaboration)
        {
            const auto& handshake = msg.handshake();
            const auto member = session->collaboration->MembershipFor(ws_data->connection_id);
            if (handshake.mode() != nlohmann::json(session->mode).get<std::string>())
            {
                conn.close("mode_mismatch");
                break;
            }
            if (handshake.profile() != session->collaboration->profile)
            {
                conn.close("unsupported_profile");
                break;
            }
            if (!member || handshake.membership_id() != member->id)
            {
                conn.close("permission_denied");
                break;
            }
            for (const auto& feature: handshake.features())
                if (!member->HasFeature(feature))
                {
                    conn.close("unsupported_feature");
                    break;
                }
        }
        // Legacy client-initiated handshakes retain informational semantics.
        IDTX_LOG(IDTX_DEBUG, "Handshake message received from client on session {}.", ws_data->session_id);
        break;
    case idtxcore::BaseMessage::kCreatePrim: {
        // Queue the creation for the session's consumer. When accepted, the
        // consumer authors the prim, broadcasts the creation to every client
        // (including this one) and sends this client the Ack. On a bad
        // type/parent it acks not-ok. Only a queue the session could not
        // accept the request onto is answered here.
        const std::uint64_t request_id = msg.request_id();
        const auto status = m_manager_->SubmitCreatePrimCommand(ws_data->session_id, msg.create_prim(),
                                                                ws_data->connection_id, request_id);
        if (status == SubmitStatus::Accepted) break;

        auto ack_msg = transport_response();
        ack_msg.set_session_id(ws_data->session_id);
        ack_msg.set_request_id(request_id);
        auto* ack = ack_msg.mutable_ack();
        ack->set_ok(false);
        ack->set_error(RejectionReason(status));

        std::string payload;
        if (ack_msg.SerializeToString(&payload)) conn.send_binary(payload);
        break;
    }
    case idtxcore::BaseMessage::kSetPrimActive: {
        // Queue the active-state change (soft delete / undo) for the
        // session's consumer. When accepted, the consumer authors the flag,
        // broadcasts a SetPrimActiveBroadcast to every client (including
        // this one) and sends this client the Ack. On an unknown or
        // non-deletable prim it acks not-ok. Only a queue the session could
        // not accept the request onto is answered here.
        const std::uint64_t request_id = msg.request_id();
        const idtxcore::SetPrimActiveRequest& req = msg.set_prim_active();
        const auto status = m_manager_->SubmitSetPrimActiveCommand(ws_data->session_id, req.prim_path(), req.active(),
                                                                   ws_data->connection_id, request_id);
        if (status == SubmitStatus::Accepted) break;

        auto ack_msg = transport_response();
        ack_msg.set_session_id(ws_data->session_id);
        ack_msg.set_request_id(request_id);
        auto* ack = ack_msg.mutable_ack();
        ack->set_ok(false);
        ack->set_error(RejectionReason(status));

        std::string payload;
        if (ack_msg.SerializeToString(&payload)) conn.send_binary(payload);
        break;
    }
    case idtxcore::BaseMessage::kSetPrimAttributes: {
        // Queue the attribute batch for the session's consumer. When
        // accepted, the consumer validates each attribute, authors the valid
        // subset, broadcasts it to every client (including this one) and
        // sends this client a SetPrimAttributesAck listing only failures.
        // Per plan D5 the ONLY response type is the Ack: a transport
        // rejection is that same message with every attribute failed.
        const std::uint64_t request_id = msg.request_id();
        const idtxcore::SetPrimAttributesRequest& req = msg.set_prim_attributes();
        const auto status =
            m_manager_->SubmitSetPrimAttributesCommand(ws_data->session_id, req, ws_data->connection_id, request_id);
        if (status == SubmitStatus::Accepted) break;

        auto ack_msg = transport_response();
        ack_msg.set_session_id(ws_data->session_id);
        ack_msg.set_request_id(request_id);
        auto* ack = ack_msg.mutable_set_prim_attributes_ack();
        ack->set_prim_path(req.prim_path());
        const idtxcore::AttributeFailureReason reason =
            (status == SubmitStatus::QueueFull) ? idtxcore::ATTRIBUTE_FAILURE_QUEUE_FULL
            : (status == SubmitStatus::RequestTooLarge)
                ? idtxcore::ATTRIBUTE_FAILURE_REQUEST_TOO_LARGE
                : idtxcore::ATTRIBUTE_FAILURE_SESSION_CLOSING; // incl. UnknownSession
        for (const auto& a: req.attributes())
        {
            auto* f = ack->add_failed();
            f->set_name(a.name());
            f->set_reason(reason);
        }
        std::string payload;
        if (ack_msg.SerializeToString(&payload)) conn.send_binary(payload);
        break;
    }
    case idtxcore::BaseMessage::kSetPrimApiSchemas:
    {
        const std::uint64_t request_id = msg.request_id();
        const auto& req = msg.set_prim_api_schemas();
        const auto status = m_manager_->SubmitSetPrimApiSchemasCommand(
            ws_data->session_id, req, ws_data->connection_id, request_id);
        if (status == SubmitStatus::Accepted) break;

        // Admission failures use the same indexed, per-schema Ack as
        // authoring failures. No stage was observed, so server_seq is 0.
        const auto reason = status == SubmitStatus::QueueFull
            ? idtxcore::API_SCHEMA_FAILURE_QUEUE_FULL
            : status == SubmitStatus::RequestTooLarge
                ? idtxcore::API_SCHEMA_FAILURE_REQUEST_TOO_LARGE
                : idtxcore::API_SCHEMA_FAILURE_SESSION_CLOSING;
        const char* detail = status == SubmitStatus::RequestTooLarge
            ? "API-schema request exceeds the admission budget" : RejectionReason(status);
        auto ack_msg = transport_response();
        ack_msg.set_session_id(ws_data->session_id);
        ack_msg.set_request_id(request_id);
        auto* ack = ack_msg.mutable_set_prim_api_schemas_ack();
        ack->set_prim_path(req.prim_path());
        for (const auto& error : idtx::session::ApiSchemaDispatcher::AllFailed(req, reason, detail))
            *ack->add_failed() = error;
        std::string payload;
        if (ack_msg.SerializeToString(&payload)) conn.send_binary(payload);
        break;
    }
    case idtxcore::BaseMessage::kSnapshotRequest: {
        // Queue a snapshot of the session's state for this client, for
        // example after it rebuilt its stage on LayerReloaded. When
        // accepted, the consumer sends it in command order, ending with a
        // SnapshotComplete that echoes request_id. Only a request the
        // session could not accept is answered here.
        const std::uint64_t request_id = msg.request_id();
        const auto status =
            m_manager_->SubmitSnapshotRequestCommand(ws_data->session_id, ws_data->connection_id, request_id);
        if (status == SubmitStatus::Accepted) break;

        auto ack_msg = transport_response();
        ack_msg.set_session_id(ws_data->session_id);
        ack_msg.set_request_id(request_id);
        auto* ack = ack_msg.mutable_ack();
        ack->set_ok(false);
        ack->set_error(RejectionReason(status));

        std::string payload;
        if (ack_msg.SerializeToString(&payload)) conn.send_binary(payload);
        break;
    }
    case idtxcore::BaseMessage::kXformBroadcast:
    case idtxcore::BaseMessage::kCreatePrimBroadcast:
    case idtxcore::BaseMessage::kSetPrimActiveBroadcast:
    case idtxcore::BaseMessage::kSetPrimAttributesBroadcast:
    case idtxcore::BaseMessage::kSetPrimAttributesAck:
    case idtxcore::BaseMessage::kSetPrimApiSchemasBroadcast:
    case idtxcore::BaseMessage::kSetPrimApiSchemasAck:
    case idtxcore::BaseMessage::kMutationReceipt:
    case idtxcore::BaseMessage::kLayerReloaded:
    case idtxcore::BaseMessage::kAck:
    case idtxcore::BaseMessage::kError:
    case idtxcore::BaseMessage::kSnapshotComplete:
        // Server-originated message types; ignore if a client sends them.
        IDTX_LOG(IDTX_DEBUG, "Ignoring server-originated message type from client.");
        break;
    case idtxcore::BaseMessage::MESSAGE_NOT_SET:
    default: {
        if (session->collaboration)
        {
            idtxcore::BaseMessage error;
            error.set_session_id(session->id);
            error.set_request_id(msg.request_id());
            error.mutable_error()->set_code("unsupported_operation");
            error.mutable_error()->set_message("The negotiated profile does not support this message.");
            conn.send_binary(error.SerializeAsString());
        }
        IDTX_LOG(IDTX_DEBUG, "Empty BaseMessage received on session {}.",
                ws_data->session_id);
        break;
    }
    }
}

void WebSocketController::SubmitCorrection(WsUserData& ws_data, const std::string& prim_path)
{
    if (prim_path.empty()) return;

    auto& request = ws_data.pending_corrections[prim_path];
    if (!request) request = std::make_shared<idtx::session::PendingCorrection>(prim_path);
    m_manager_->SubmitCorrectionCommand(ws_data.session_id, ws_data.connection_id, request);
}

std::shared_ptr<idtx::session::RuntimePresence> WebSocketController::PresenceFor(const std::string& session_id)
{
    std::lock_guard lock(m_presence_mutex_);
    auto& presence = m_presence_[session_id];
    if (!presence) presence = std::make_shared<idtx::session::RuntimePresence>();
    return presence;
}

void WebSocketController::BroadcastPresence(idtx::session::Session& session, const nlohmann::json& event)
{
    if (event.empty() || !session.collaboration || session.mode != idtx::dto::SessionMode::CollaborativeRuntime) return;
    const auto payload = event.dump();
    std::shared_lock lock(session.clients_mutex);
    for (const auto& [id, connection]: session.clients)
    {
        const auto member = session.collaboration->MembershipFor(id);
        if (member && member->HasFeature("runtime_presence_v1") && member->permissions.presence_read)
            connection->send_text(payload);
    }
}

void WebSocketController::OnPresence(crow::websocket::connection& conn, WsUserData& data, const std::string& payload)
{
    using Json = nlohmann::json;
    Json response = {{"type", "presence.result"}, {"ok", false}};
    const auto reply_error = [&](const char* code) {
        response["error"] = code;
        conn.send_text(response.dump());
    };
    const auto session = data.session.lock();
    if (!session)
    {
        reply_error("session_closing");
        return;
    }
    // Enforce mode before parsing or allocating any presence state.
    if (session->mode != idtx::dto::SessionMode::CollaborativeRuntime)
    {
        reply_error("mode_mismatch");
        return;
    }
    if (!session->collaboration || !data.presence_negotiated)
    {
        reply_error("unsupported_feature");
        return;
    }
    const auto member = session->collaboration->MembershipFor(data.connection_id);
    if (!member)
    {
        reply_error("membership_expired");
        return;
    }
    if (payload.size() > idtx::session::RuntimePresence::kMaxFrameBytes)
    {
        reply_error("request_too_large");
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= data.presence_budget_reset)
    {
        data.presence_budget_reset = now + std::chrono::seconds(1);
        data.presence_requests = 0;
    }
    if (++data.presence_requests > 60)
    {
        conn.close("presence_rate_limited");
        return;
    }
    try
    {
        const auto request = Json::parse(payload);
        if (!request.is_object())
        {
            reply_error("invalid_request");
            return;
        }
        if (request.contains("request_id"))
        {
            const auto& id = request["request_id"];
            if ((!id.is_string() && !id.is_number_unsigned()) || id.dump().size() > 130)
            {
                reply_error("invalid_request");
                return;
            }
            response["request_id"] = id;
        }
        if (request.contains("session_id") && request["session_id"] != session->id)
        {
            reply_error("session_mismatch");
            return;
        }
        auto presence = PresenceFor(session->id);
        BroadcastPresence(*session, presence->Expire());
        const auto result = presence->Apply(member->id, data.connection_id, request, member->permissions.presence_read,
                                            member->permissions.presence_publish && member->role != "observer");
        response["ok"] = result.ok;
        if (!result.ok) response["error"] = result.error;
        if (!result.reply.empty()) response["result"] = result.reply;
        // Recheck rights at send time; revocation may race validation.
        if (!session->collaboration->Authorize(data.connection_id, "read"))
        {
            conn.close("membership_expired");
            return;
        }
        conn.send_text(response.dump());
        BroadcastPresence(*session, result.event);
    }
    catch (const nlohmann::json::exception&)
    {
        reply_error("invalid_request");
    }
}

void WebSocketController::MaintainConnections()
{
    std::unique_lock wait_lock(m_maintenance_mutex_);
    while (!m_stopping_)
    {
        if (m_maintenance_wake_.wait_for(wait_lock, std::chrono::milliseconds(250), [this] { return m_stopping_; }))
            break;
        wait_lock.unlock();
        try
        {
            std::set<std::string> live;
            for (const auto& session: m_manager_->List())
            {
                live.insert(session->id);
                if (!session->collaboration) continue;
                std::set<std::string> publishers;
                {
                    std::shared_lock client_lock(session->clients_mutex);
                    for (const auto& [id, connection]: session->clients)
                    {
                        const auto member = session->collaboration->MembershipFor(id);
                        if (!member)
                        {
                            connection->close("membership_expired");
                            continue;
                        }
                        if (member->HasFeature("runtime_presence_v1") && member->permissions.presence_publish &&
                            member->role != "observer")
                            publishers.insert(member->id);
                    }
                }
                std::shared_ptr<idtx::session::RuntimePresence> presence;
                {
                    std::lock_guard lock(m_presence_mutex_);
                    const auto found = m_presence_.find(session->id);
                    if (found != m_presence_.end()) presence = found->second;
                }
                if (!presence) continue;
                for (const auto& member: presence->Members())
                    if (!publishers.contains(member)) BroadcastPresence(*session, presence->Remove(member));
                BroadcastPresence(*session, presence->Expire());
            }
            {
                std::lock_guard lock(m_presence_mutex_);
                for (auto it = m_presence_.begin(); it != m_presence_.end();)
                    if (!live.contains(it->first))
                        it = m_presence_.erase(it);
                    else
                        ++it;
            }
        }
        catch (const std::exception& e)
        {
            IDTX_LOG(IDTX_WARN, "Presence maintenance failed: {}", e.what());
        }
        wait_lock.lock();
    }
}
