/**
 * @file Session.h
 * @brief Per-collaboration session state owned by SessionManager.
 *
 * A Session bundles:
 *   - the immutable identity (UUID, USD file path under uploads/)
 *   - the authoritative server-side UsdStage
 *   - the set of currently connected websocket clients
 *   - the command queue through which every stage access is serialized
 *
 * The class deliberately exposes its members directly: it is an aggregate
 * used by SessionManager and StageNoticeListener, not a public API.
 *
 * Threading model: the stage and every field documented as "consumer-only"
 * are touched exclusively by the session's command consumer (the handler
 * driven by @c commands), which runs at most one command at a time. They
 * therefore need no locking. The client registry is shared with the
 * websocket threads and is guarded by @c clients_mutex.
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <deque>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>

#include <crow/websocket.h>

#include <pxr/pxr.h>
#include <pxr/base/tf/notice.h>
#include <pxr/usd/usd/stage.h>

#include "dto/SessionDto.h"
#include "SessionCommand.h"
#include "SessionCommandScheduler.h"
#include "SessionVersions.h"
#include "CollaborationContract.h"
#include "OperationEvidence.h"

namespace idtx
{
namespace session
{

class StageNoticeListener; // forward decl, defined in StageNoticeListener.h

struct Session
{
    struct OperationReceipt
    {
        std::string id;
        std::string kind;
        std::string idempotency_key;
        std::string expected_revision;
        std::shared_future<CommitResult> result;
    };
    std::string id;
    std::string usd_file;                    // relative to uploads/
    std::filesystem::path usd_file_absolute; // resolved on-disk path
    pxr::UsdStageRefPtr stage;               // consumer-only
    std::chrono::system_clock::time_point created_at = std::chrono::system_clock::now();

    // Editing/runtime mode of the session (see idtx::dto::SessionMode). This
    // is populated by SessionManager::Create() from the client's REST body
    // and is used by WebSocketController/SessionManager to enforce single-
    // editor semantics.
    idtx::dto::SessionMode mode = idtx::dto::SessionMode::SingleEdit;
    // Null retains the legacy Poser protocol and content policy. Embedded
    // sessions carry one server-enforced policy shared by every member.
    std::shared_ptr<CollaborationContract> collaboration;

    // Per-session command queue. Every read or write of the stage is
    // submitted here and executed by a single consumer on the shared worker
    // executor, in submission order.
    std::shared_ptr<SessionCommandScheduler> commands;

    // Protect the connected-client registry. Senders look connections up
    // under a shared lock; attach/detach take it exclusively. A connection is
    // only ever dereferenced while this lock is held, so a connection that
    // has been detached can never be written to.
    mutable std::shared_mutex clients_mutex;
    std::unordered_map<ConnectionId, crow::websocket::connection*> clients;

    // Set to steady_clock::now() when the client set becomes empty (and at
    // creation, since a new session starts with no clients); reset whenever a
    // client attaches. Read by the SessionManager idle reaper to decide when a
    // session has been unused long enough to destroy. Guarded by clients_mutex.
    std::optional<std::chrono::steady_clock::time_point> empty_since = std::chrono::steady_clock::now();

    // The listener that observes stage changes for this session and drives
    // the broadcast. It owns the pxr::TfNotice::Key and revokes the
    // registration on destruction. Which client caused a change, and whether
    // it is a reload, a prim creation or an active-state change, is read from
    // the sending thread's AuthoringContext, because a reload of a shared
    // layer delivers the notice on the reloading thread rather than on this
    // session's consumer.
    std::shared_ptr<StageNoticeListener> listener;

    // Every layer the stage composes (UsdStage::GetUsedLayers()): root,
    // sublayers, references, payloads and the session layer. A reload of a
    // layer pauses exactly the sessions listing it. Guarded by
    // idtx::concurrency::SharedLayers(): written while holding it shared, by
    // Create() and by commands that add or drop layers (payload changes, and
    // active-state changes, which prune or restore a subtree with whatever it
    // references), and by a reload while holding it exclusively; read by a
    // reload.
    pxr::SdfLayerHandleVector used_layers;

    // Per-session state version. Incremented once for every stage change
    // observed by the listener and for every correction, and stamped on outgoing broadcasts, acks and
    // snapshots as BaseMessage.server_seq. Touched by the consumer, and by a
    // reload on another thread while the consumer is paused; the pause orders
    // the two.
    std::atomic<std::uint64_t> server_seq{0};

    // Which versions changed which prim and which were sent to which
    // connection. Used by the consumer to reject updates made on an outdated
    // state.
    SessionVersions versions;
    OperationEvidence operation_evidence;

    // On-disk sidecar layer that backs the stage's session layer. Client
    // edits are authored into the session layer, which is this named file,
    // so persisting is a plain SdfLayer::Save(). Convention:
    // "<uploads_root>/sessions/<session-id>.usda". Opening a stage with this
    // file as the session layer on a subsequent run restores prior state.
    std::filesystem::path sidecar_path;

    // Set to true whenever a transform update is applied and reset to false
    // once the session layer has been saved to the sidecar. Atomic because
    // the SessionFlusher thread reads it to decide which sessions need a
    // flush command.
    std::atomic<bool> dirty{false};

    // When true, the session's sidecar overrides are committed back into the
    // original USD file when the session is destroyed (by explicit DELETE or
    // the idle reaper). When false, overrides live only in the sidecar until
    // an explicit POST /commit; a teardown with uncommitted overrides logs a
    // warning so the potential data-loss event is visible in monitoring.
    bool auto_commit = false;

    // Mode and durability are independent. Metadata contains persisted ACL and
    // content-policy configuration, never authenticated connections or players.
    std::string persistence_policy = "ephemeral";
    std::int64_t idle_timeout_seconds = 0;
    std::int64_t ttl_seconds = 0;
    std::string epoch;
    mutable std::mutex persistence_mutex;
    std::string base_revision;    // guarded by persistence_mutex
    std::string content_revision; // current source; publish base stays fixed across other writers' reloads
    nlohmann::json persistence_metadata = nlohmann::json::object();
    std::atomic<std::uint64_t> durable_seq{0};
    std::deque<OperationReceipt> operations; // guarded by persistence_mutex
    bool retain_checkpoint = true;           // false only after explicit end
};

} // namespace session
} // namespace idtx
