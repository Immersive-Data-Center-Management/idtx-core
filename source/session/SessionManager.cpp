#include "SessionManager.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/editTarget.h>
#include <pxr/usd/usd/timeCode.h>
#include <pxr/usd/usd/tokens.h>
#include <pxr/usd/usdGeom/xformable.h>
#include <pxr/usd/usdGeom/xformCommonAPI.h>
#include <pxr/usd/sdf/changeBlock.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/sdf/payload.h>
#include <pxr/usd/sdf/primSpec.h>
#include <pxr/usd/sdf/reference.h>
#include <pxr/usd/sdf/types.h>
#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/vec3d.h>
#include <pxr/base/gf/vec3f.h>

#include <idtx/proto/base.pb.h>
#include <idtx/proto/transform.pb.h>
#include <idtx/proto/prim.pb.h>
#include <idtx/proto/attribute.pb.h>

#include "concurrency/SharedLayerLock.h"
#include "concurrency/WorkerExecutor.h"
#include "ApiSchemaDispatcher.h"
#include "AttributeDispatcher.h"
#include "AuthoringContext.h"
#include "EmbeddedContent.h"
#include "PrimDispatcher.h"
#include "ProtoVtCodec.h"
#include "ReferencePathResolver.h"
#include "StageCommitter.h"
#include "SessionPersistence.h"
#include "StageNoticeListener.h"
#include "TransformDispatcher.h"
#include "thumbnails/ThumbnailWorker.h"
#include "utils/Uuid.h"
namespace idtx
{
namespace session
{

namespace
{

// Helper for std::visit over the command variant.
template <typename... Handlers> struct Overloaded : Handlers...
{
    using Handlers::operator()...;
};

std::string CorrelatedPayload(Session& session, const std::string& payload, ConnectionId origin,
                              std::uint64_t request_id, bool retain = true)
{
    if (!session.collaboration || payload.empty()) return payload;
    idtxcore::BaseMessage msg;
    if (!msg.ParseFromString(payload)) return payload;
    msg.set_epoch(session.epoch);
    const auto member = session.collaboration->MembershipFor(origin);
    if (member) msg.set_origin_membership_id(member->id);
    msg.set_request_id(request_id);
    auto result = msg.SerializeAsString();
    if (retain && member && request_id)
        session.operation_evidence.Record(member->id, request_id, result,
                                          msg.has_ack() || msg.has_set_prim_attributes_ack() ||
                                              msg.has_set_prim_api_schemas_ack());
    return result;
}

bool ReadResolvedTransform(const pxr::UsdStageRefPtr& stage, const std::string& prim_path_str,
                           idtxcore::SeparateTransform& out_sep, idtxcore::Matrix4dTransform& out_mat,
                           bool& out_use_matrix)
{
    if (!stage || !pxr::SdfPath::IsValidPathString(prim_path_str)) return false;
    pxr::UsdPrim prim = stage->GetPrimAtPath(pxr::SdfPath(prim_path_str));
    if (!prim) return false;

    pxr::UsdGeomXformable xformable(prim);
    if (!xformable) return false;

    pxr::UsdGeomXformCommonAPI api(prim);
    if (api)
    {
        pxr::GfVec3d t;
        pxr::GfVec3f r;
        pxr::GfVec3f s;
        pxr::GfVec3f pivot;
        pxr::UsdGeomXformCommonAPI::RotationOrder order;
        if (api.GetXformVectorsByAccumulation(&t, &r, &s, &pivot, &order, pxr::UsdTimeCode::Default()))
        {
            out_sep.mutable_translation()->set_x(t[0]);
            out_sep.mutable_translation()->set_y(t[1]);
            out_sep.mutable_translation()->set_z(t[2]);
            out_sep.mutable_rotation()->set_x(r[0]);
            out_sep.mutable_rotation()->set_y(r[1]);
            out_sep.mutable_rotation()->set_z(r[2]);
            out_sep.mutable_scale()->set_x(s[0]);
            out_sep.mutable_scale()->set_y(s[1]);
            out_sep.mutable_scale()->set_z(s[2]);
            out_use_matrix = false;
            return true;
        }
    }

    pxr::GfMatrix4d local(1.0);
    bool resets = false;
    if (!xformable.GetLocalTransformation(&local, &resets, pxr::UsdTimeCode::Default())) return false;

    out_mat.set_m00(local[0][0]);
    out_mat.set_m01(local[0][1]);
    out_mat.set_m02(local[0][2]);
    out_mat.set_m03(local[0][3]);
    out_mat.set_m10(local[1][0]);
    out_mat.set_m11(local[1][1]);
    out_mat.set_m12(local[1][2]);
    out_mat.set_m13(local[1][3]);
    out_mat.set_m20(local[2][0]);
    out_mat.set_m21(local[2][1]);
    out_mat.set_m22(local[2][2]);
    out_mat.set_m23(local[2][3]);
    out_mat.set_m30(local[3][0]);
    out_mat.set_m31(local[3][1]);
    out_mat.set_m32(local[3][2]);
    out_mat.set_m33(local[3][3]);
    out_use_matrix = true;
    return true;
}

/// Build a BaseMessage(xform_broadcast) for @p prim_path from the resolved
/// Assemble a BaseMessage(xform_broadcast) for @p prim_path from already-read
/// transform values (no server_seq). The live path reads them off the stage;
/// the join snapshot reads them straight from the session layer via Sdf.
idtxcore::BaseMessage AssembleXformBroadcast(const Session& session, const std::string& prim_path,
                                             idtxcore::SeparateTransform sep, idtxcore::Matrix4dTransform mat,
                                             bool use_matrix)
{
    idtxcore::BaseMessage msg;
    msg.set_session_id(session.id);
    auto* bcast = msg.mutable_xform_broadcast();
    bcast->set_client_id(""); // server-originated

    auto* upd = bcast->mutable_update();
    upd->set_session_id(session.id);
    upd->set_usd_file(session.usd_file);
    upd->set_prim_path(prim_path);
    upd->set_timestamp(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
    if (use_matrix)
        *upd->mutable_matrix() = std::move(mat);
    else
        *upd->mutable_seperate() = std::move(sep);

    return msg;
}

/// transform on @p session's stage, without a server_seq. Returns nullopt when
/// the prim has no readable transform.
std::optional<idtxcore::BaseMessage> BuildBroadcastMessage(const Session& session, const std::string& prim_path)
{
    idtxcore::SeparateTransform sep;
    idtxcore::Matrix4dTransform mat;
    bool use_matrix = false;
    if (!ReadResolvedTransform(session.stage, prim_path, sep, mat, use_matrix)) return std::nullopt;

    return AssembleXformBroadcast(session, prim_path, std::move(sep), std::move(mat), use_matrix);
}

/// Serialized BuildBroadcastMessage() stamped with @p server_seq. Shared by
/// the live broadcast and the join snapshot.
bool BuildBroadcastPayload(const Session& session, const std::string& prim_path, std::uint64_t server_seq,
                           std::string& out_payload)
{
    std::optional<idtxcore::BaseMessage> msg = BuildBroadcastMessage(session, prim_path);
    if (!msg) return false;
    msg->set_server_seq(server_seq);
    return msg->SerializeToString(&out_payload);
}

// Build a serialized BaseMessage(create_prim_broadcast) describing @p prim
// (created under @p parent_path with the given @p type) stamped with
// @p server_seq. Only the attribute fields that apply to the type are set. For
// a reference prim the arc kind and broadcast reference path are included. When
// @p transform_src is non-null AND the prim's transform was actually authored
// (CreatedPrim::has_transform), its local transform is echoed verbatim onto the
// broadcast (the live-create path); a transform the server could not author is
// dropped. The join snapshot omits it and conveys position through a separate
// local xform frame instead.
std::string SerializeCreatePrimBroadcast(const Session& session, const std::string& parent_path,
                                         idtxcore::PrimType type, const CreatedPrim& prim, std::uint64_t server_seq,
                                         const idtxcore::CreatePrimRequest* transform_src = nullptr)
{
    idtxcore::BaseMessage msg;
    msg.set_session_id(session.id);
    msg.set_server_seq(server_seq);

    auto* bcast = msg.mutable_create_prim_broadcast();
    bcast->set_parent_path(parent_path);
    bcast->set_prim_name(prim.name);
    bcast->set_type(type);
    if (prim.has_size) bcast->set_size(prim.size);
    if (prim.has_height) bcast->set_height(prim.height);
    if (prim.has_radius) bcast->set_radius(prim.radius);
    if (prim.has_axis) bcast->set_axis(prim.axis);
    if (prim.has_width) bcast->set_width(prim.width);
    if (prim.has_length) bcast->set_length(prim.length);
    if (prim.has_ref)
    {
        bcast->set_ref_type(prim.ref_type);
        bcast->set_reference_path(prim.reference_path);
    }
    for (const auto& attribute : prim.attributes)
        *bcast->add_attributes() = attribute;

    if (transform_src && prim.has_transform)
    {
        // Echo the request's local transform only when PrimDispatcher actually
        // authored it onto the prim (prim.has_transform). A transform that
        // could not be authored — the prim is not xformable, e.g. a reference
        // to a non-xformable target — is dropped so clients never place a
        // transform the server never applied. Per-field has_* accessors keep
        // this independent of the oneof's name.
        if (transform_src->has_seperate())
            *bcast->mutable_seperate() = transform_src->seperate();
        else if (transform_src->has_matrix())
            *bcast->mutable_matrix() = transform_src->matrix();
    }

    std::string payload;
    msg.SerializeToString(&payload);
    return payload;
}

// Build a serialized BaseMessage(set_prim_active_broadcast) for @p prim_path
// stamped with @p server_seq. Announces a soft delete (@p active == false) or
// its undo. Shared by the live broadcast and the join snapshot.
std::string SerializeSetPrimActiveBroadcast(const Session& session, const std::string& prim_path, bool active,
                                            std::uint64_t server_seq)
{
    idtxcore::BaseMessage msg;
    msg.set_session_id(session.id);
    msg.set_server_seq(server_seq);

    auto* bcast = msg.mutable_set_prim_active_broadcast();
    bcast->set_prim_path(prim_path);
    bcast->set_active(active);

    std::string payload;
    msg.SerializeToString(&payload);
    return payload;
}

std::string SerializeAck(const Session& session, std::uint64_t request_id, std::uint64_t server_seq, bool ok,
                         const char* error)
{
    idtxcore::BaseMessage msg;
    msg.set_session_id(session.id);
    msg.set_request_id(request_id);
    msg.set_server_seq(server_seq);
    auto* ack = msg.mutable_ack();
    ack->set_ok(ok);
    if (!ok) ack->set_error(error);

    std::string payload;
    msg.SerializeToString(&payload);
    return payload;
}

SessionManager::SubmitStatus ToSubmitStatus(const CommandAdmissionStatus status)
{
    switch (status)
    {
    case CommandAdmissionStatus::Accepted:
        return SessionManager::SubmitStatus::Accepted;
    case CommandAdmissionStatus::QueueFull:
        return SessionManager::SubmitStatus::QueueFull;
    case CommandAdmissionStatus::Stopping:
    default:
        return SessionManager::SubmitStatus::SessionClosing;
    }
}

// ---------------------------------------------------------------------------
// Attribute-batch helpers
// ---------------------------------------------------------------------------

// Admission budgets. These are defaults; exact production limits are a
// deployment decision. The command scheduler is bounded by command
// COUNT, not payload bytes, so these guard against a single oversized request.
constexpr int         kMaxAttributesPerRequest = 1024;
constexpr std::size_t kMaxRequestBytes         = 8u * 1024 * 1024;  // 8 MiB
constexpr std::size_t kMaxTotalComponents      = 1u << 22;          // ~4M lane entries
constexpr std::size_t kMaxTotalStringBytes     = 4u * 1024 * 1024;  // 4 MiB

bool AttributeRequestExceedsBudget(const idtxcore::SetPrimAttributesRequest& req)
{
    if (req.attributes_size() > kMaxAttributesPerRequest) return true;
    if (req.ByteSizeLong() > kMaxRequestBytes) return true;
    std::size_t comps = 0;
    std::size_t strbytes = 0;
    for (const auto& a : req.attributes())
    {
        if (!a.has_value()) continue;
        const auto& v = a.value();
        comps += static_cast<std::size_t>(v.doubles_size()) + v.ints_size()
               + v.uints_size() + v.bools_size() + v.strings_size();
        for (const auto& s : v.strings()) strbytes += s.size();
    }
    return comps > kMaxTotalComponents || strbytes > kMaxTotalStringBytes;
}

// Scene-root asset context for authoring and snapshot read-back.
AttributeAssetContext BuildAssetContext(const Session& session, const std::string& uploads_root)
{
    AttributeAssetContext ctx;
    ctx.uploads_root = std::filesystem::path(uploads_root);
    if (session.stage)
    {
        if (const pxr::SdfLayerHandle root = session.stage->GetRootLayer())
            ctx.root_layer_dir = std::filesystem::path(root->GetRealPath()).parent_path();
    }
    return ctx;
}

// An edit of a gprim's dimensions or axis also re-authors its extent, unless
// the request's own extent was authored, so the stored bounds follow the shape.
// The extent joins the authored subset, and so the broadcast.
void AppendComputedExtent(const pxr::UsdStageRefPtr& stage,
                          const idtxcore::SetPrimAttributesRequest& req,
                          const AttributeAssetContext& assets,
                          AttributeDispatcher::AuthoringResult& result)
{
    bool dimensions = false;
    for (const auto& r : result.attributes)
    {
        if (r.ok && r.name == "extent") return;
        dimensions = dimensions || (r.ok && AttributeDispatcher::AffectsExtent(r.name));
    }
    if (!dimensions) return;
    AttributeDispatcher::AttributeResult extent;
    if (AttributeDispatcher::AuthorComputedExtent(
            stage->GetPrimAtPath(pxr::SdfPath(req.prim_path())), assets, extent))
        result.attributes.push_back(std::move(extent));
}

// Build a serialized BaseMessage(set_prim_attributes_broadcast) from the
// pre-encoded wire values of the successfully authored attributes, preserving
// role and array-ness (no type inference after authoring).
std::string SerializeSetPrimAttributesBroadcast(
    const Session& session, const std::string& prim_path,
    const std::vector<AttributeDispatcher::AttributeResult>& authored,
    std::uint64_t server_seq)
{
    idtxcore::BaseMessage msg;
    msg.set_session_id(session.id);
    msg.set_server_seq(server_seq);
    auto* bcast = msg.mutable_set_prim_attributes_broadcast();
    bcast->set_prim_path(prim_path);
    for (const auto& r : authored)
    {
        if (!r.ok) continue;
        *bcast->add_attributes() = r.wire;
    }
    std::string payload;
    msg.SerializeToString(&payload);
    return payload;
}

// Snapshot overload: the authored attributes are already PrimAttribute values.
std::string SerializeSetPrimAttributesBroadcast(
    const Session& session, const std::string& prim_path,
    const std::vector<idtxcore::PrimAttribute>& attrs, std::uint64_t server_seq)
{
    idtxcore::BaseMessage msg;
    msg.set_session_id(session.id);
    msg.set_server_seq(server_seq);
    auto* bcast = msg.mutable_set_prim_attributes_broadcast();
    bcast->set_prim_path(prim_path);
    for (const auto& a : attrs) *bcast->add_attributes() = a;
    std::string payload;
    msg.SerializeToString(&payload);
    return payload;
}

std::string SerializeSetPrimAttributesAck(
    const Session& session, std::uint64_t request_id, std::uint64_t server_seq,
    const std::string& prim_path, const std::vector<idtxcore::AttributeError>& failed)
{
    idtxcore::BaseMessage msg;
    msg.set_session_id(session.id);
    msg.set_request_id(request_id);
    msg.set_server_seq(server_seq);
    auto* ack = msg.mutable_set_prim_attributes_ack();
    ack->set_prim_path(prim_path);
    for (const auto& e : failed) *ack->add_failed() = e;
    std::string payload;
    msg.SerializeToString(&payload);
    return payload;
}

// Collect the failed entries of an authoring result into wire AttributeErrors.
std::vector<idtxcore::AttributeError> FailuresOf(
    const AttributeDispatcher::AuthoringResult& result)
{
    std::vector<idtxcore::AttributeError> failed;
    for (const auto& r : result.attributes)
    {
        if (r.ok) continue;
        idtxcore::AttributeError e;
        e.set_name(r.name);
        e.set_reason(AttributeDispatcher::ToProto(r.reason));
        if (!r.detail.empty()) e.set_detail(r.detail);
        failed.push_back(std::move(e));
    }
    return failed;
}

// Mark every attribute of a request failed with one reason (prim-level or
// transport rejection), using the request's attribute names.
std::vector<idtxcore::AttributeError> AllFailed(
    const idtxcore::SetPrimAttributesRequest& req, idtxcore::AttributeFailureReason reason)
{
    std::vector<idtxcore::AttributeError> failed;
    failed.reserve(req.attributes_size());
    for (const auto& a : req.attributes())
    {
        idtxcore::AttributeError e;
        e.set_name(a.name());
        e.set_reason(reason);
        failed.push_back(std::move(e));
    }
    return failed;
}

// API-schema batches have the same bounded admission and ordered echo model
// as attributes, but author list-edit metadata rather than attribute defaults.
bool ApiSchemaRequestExceedsBudget(const idtxcore::SetPrimApiSchemasRequest& req)
{
    constexpr int kMaxOperations = 1024;
    constexpr std::size_t kMaxSchemas = 1024;
    if (req.operations_size() > kMaxOperations || req.ByteSizeLong() > kMaxRequestBytes) return true;
    std::size_t count = 0;
    for (const auto& op : req.operations())
    {
        count += op.schemas_size();
        if (count > kMaxSchemas) return true;
    }
    return false;
}

std::string SerializeSetPrimApiSchemasBroadcast(
    const Session& session, const std::string& prim_path,
    const std::vector<idtxcore::ApiSchemaListOperation>& operations,
    std::uint64_t seq, bool replace = false)
{
    idtxcore::BaseMessage msg;
    msg.set_session_id(session.id);
    msg.set_server_seq(seq);
    auto* broadcast = msg.mutable_set_prim_api_schemas_broadcast();
    broadcast->set_prim_path(prim_path);
    broadcast->set_replace(replace);
    for (const auto& op : operations) *broadcast->add_operations() = op;
    std::string payload;
    if (!msg.SerializeToString(&payload)) return {};
    return payload;
}


/// True if the prim at @p path, which the session's own layer has specs for,
/// is no longer part of @p stage because the file defining it no longer does,
/// for example after another session committed its deletion. Only the
/// session's own `over` is left then, or nothing at all. A prim merely pruned
/// below an inactive (soft-deleted) ancestor is not removed: its specs must
/// stay so that undoing the delete restores it.
bool IsRemovedFromStage(const pxr::UsdStageRefPtr& stage, const pxr::SdfPath& path)
{
    if (!stage) return false;
    if (const pxr::UsdPrim prim = stage->GetPrimAtPath(path)) return !prim.IsDefined();

    // Not on the stage at all: removed, unless the nearest ancestor that is on
    // the stage is inactive and prunes it.
    for (pxr::SdfPath ancestor_path = path.GetParentPath();
         !ancestor_path.IsEmpty() && ancestor_path != pxr::SdfPath::AbsoluteRootPath();
         ancestor_path = ancestor_path.GetParentPath())
    {
        if (const pxr::UsdPrim ancestor = stage->GetPrimAtPath(ancestor_path)) return ancestor.IsActive();
    }
    return true;
}

/// Remove from @p session's own layer the specs of every prim a reload
/// removed from its stage (see IsRemovedFromStage()), together with their
/// subtrees. Returns how many prim specs were removed. Must run while the
/// session's consumer is paused.
std::size_t DropSpecsOfRemovedPrims(Session& session)
{
    if (!session.stage) return 0;
    const pxr::SdfLayerHandle session_layer = session.stage->GetSessionLayer();
    if (!session_layer) return 0;

    std::vector<pxr::SdfPath> removed;
    session_layer->Traverse(pxr::SdfPath::AbsoluteRootPath(), [&](const pxr::SdfPath& p) {
        if (p.IsPrimPath() && IsRemovedFromStage(session.stage, p)) removed.push_back(p);
    });

    // Ancestors first, so a removed prim's descendants go with its spec.
    std::sort(removed.begin(), removed.end(), [](const pxr::SdfPath& a, const pxr::SdfPath& b) {
        return a.GetPathElementCount() < b.GetPathElementCount();
    });

    std::vector<pxr::SdfPath> dropped;
    for (const pxr::SdfPath& path: removed)
    {
        const bool below_dropped =
            std::any_of(dropped.begin(), dropped.end(), [&](const pxr::SdfPath& d) { return path.HasPrefix(d); });
        if (below_dropped) continue;

        const pxr::SdfPrimSpecHandle spec = session_layer->GetPrimAtPath(path);
        if (!spec) continue;
        const pxr::SdfPath parent_path = path.GetParentPath();
        const pxr::SdfPrimSpecHandle parent = parent_path == pxr::SdfPath::AbsoluteRootPath()
                                                  ? session_layer->GetPseudoRoot()
                                                  : session_layer->GetPrimAtPath(parent_path);
        if (parent && parent->RemoveNameChild(spec)) dropped.push_back(path);
    }
    return dropped.size();
}

} // namespace

SessionManager::SessionManager(idtx::utils::UsdFileLocator file_locator, std::chrono::seconds idle_timeout,
                               std::size_t worker_count, std::shared_ptr<idtx::thumbnails::ThumbnailWorker> thumbnails)
    : m_executor_(std::make_shared<idtx::concurrency::WorkerExecutor>(std::max<std::size_t>(worker_count, 1))),
      m_locator_(std::move(file_locator)),
      m_thumbnails_(std::move(thumbnails)),
      m_sessions_dir_(std::filesystem::path(m_locator_.GetSessionRoot())),
      m_idle_timeout_(idle_timeout)
{
    // Per-session sidecar layers live under "<sessions_root>/". Create
    // it up front so Create() can drop sidecars without a per-call mkdir race.
    std::error_code ec;
    std::filesystem::create_directories(m_sessions_dir_, ec);
    if (ec)
    {
        IDTX_LOG(IDTX_WARN, "Could not create sessions dir '{}': {}. Sidecar persistence may fail.",
                 m_sessions_dir_.string(), ec.message());
    }

    IDTX_LOG(IDTX_INFO, "Session command executor started with {} worker(s).", m_executor_->WorkerCount());

    m_layer_thread_ = std::thread(&SessionManager::LayerThreadRun, this);
    RestorePersistentSessions();

    // Per-session expiry can be enabled even when the legacy default is zero.
    m_reaper_thread_ = std::thread(&SessionManager::ReaperRun, this);
}

SessionManager::~SessionManager()
{
    // Stop the reaper thread before touching m_sessions_ so it cannot race the
    // teardown below. Mirrors the ThumbnailWorker shutdown handshake.
    {
        std::lock_guard<std::mutex> lk(m_reaper_mutex_);
        m_reaper_stop_ = true;
    }
    m_reaper_cv_.notify_all();
    if (m_reaper_thread_.joinable()) m_reaper_thread_.join();

    // Take the sessions out of the map first and tear them down without
    // m_mutex_ held: a command that is still draining may call back into the
    // manager (for example a commit that queues its reload). Until their
    // teardown finishes they stay in m_closing_, where a reload finds them.
    std::vector<std::shared_ptr<Session>> sessions;
    {
        std::unique_lock lk(m_mutex_);
        for (auto& [id, session]: m_sessions_)
        {
            (void)id;
            sessions.push_back(session);
            m_closing_.push_back(session);
        }
        m_sessions_.clear();
    }

    // Deterministic teardown, per session:
    //   1. Stop admission and let the consumer finish accepted commands.
    //   2. Revoke the StageNoticeListener so no notice can fire against a
    //      half-destroyed Session while we're clearing state.
    //   3. Clear the stage's session layer to drop the overrides before the
    //      last UsdStage refcount goes away. Without this, the USD teardown
    //      path can race with a concurrent SdfLayer::FindOrOpen() on the same
    //      on-disk path from the thumbnail worker: the layer registry may
    //      briefly observe a partially-torn-down layer and hand it back to the
    //      caller, which then crashes when the last strong reference drops.
    //   4. Only then drop the shared_ptrs, releasing the UsdStage handles
    //      and, transitively, the SdfLayers.
    for (auto& session: sessions)
    {
        TeardownSession(session);
    }
    sessions.clear();

    // Reloads queued by commits that finished during the teardown still run;
    // the thread exits once its queue is empty.
    {
        std::lock_guard lk(m_layer_mutex_);
        m_layer_stop_ = true;
    }
    m_layer_cv_.notify_all();
    if (m_layer_thread_.joinable()) m_layer_thread_.join();

    // Every session is idle, so no drain task can be pending. Joining here
    // guarantees no worker thread outlives the manager.
    m_executor_->Stop();

    // Every holder of the file-write slot (uploads, commit commands, layer
    // jobs) is gone by now; a slot released later would touch a destroyed
    // semaphore.
    const bool slot_free = m_commit_slot_.try_acquire();
    if (!slot_free) IDTX_LOG(IDTX_ERROR, "SessionManager destroyed while the file-write slot is still held.");
    assert(slot_free);
}

void SessionManager::TeardownSession(const std::shared_ptr<Session>& session)
{
    if (!session) return;

    if (session->commands)
    {
        session->commands->CloseAdmission();
        session->commands->WaitIdle();
    }
    // Close from a worker, never a Crow IO callback. Crow may dispatch close
    // inline on an IO thread; doing that while holding clients_mutex would
    // reenter DetachClient and deadlock. The worker queues it onto IO instead.
    const bool closing_queued = m_executor_->Post([session] {
        std::shared_lock lock(session->clients_mutex);
        for (const auto& [id, connection]: session->clients)
            connection->close("session_ended");
    });
    if (!closing_queued) IDTX_LOG(IDTX_WARN, "Could not queue client closure for session {}", session->id);
    // From here on no command of this session runs, so this thread has the
    // stage to itself, apart from a reload that pauses the session (which
    // still finds it in m_closing_) - held off by the shared lock below.

    if (session->listener) session->listener->Revoke();

    // Order: commit slot, then SharedLayers(), as everywhere else.
    FileWriteSlot commit_slot;
    if (session->auto_commit)
    {
        m_commit_slot_.acquire();
        commit_slot = FileWriteSlot(m_commit_slot_);
    }
    std::shared_lock layers(idtx::concurrency::SharedLayers());

    const pxr::SdfLayerHandle session_layer =
        session->stage ? session->stage->GetSessionLayer() : pxr::SdfLayerHandle();
    const bool has_overrides = session_layer && !session_layer->IsEmpty();
    bool preserve = session->persistence_policy == "persistent_workspace" && session->retain_checkpoint;
    if (session->persistence_policy == "persistent_workspace")
    {
        std::string error;
        if (!Checkpoint(*session, error))
        {
            preserve = true;
            IDTX_LOG(IDTX_ERROR, "Final checkpoint failed for {}: {}", session->id, error);
        }
    }

    // Auto-commit on destroy folds the sidecar overrides back into the original
    // file (preserving composition arcs). The file's layer is then reloaded
    // like after any commit, so the other sessions using it show the
    // committed content and a later commit of theirs flattens it rather than
    // overwriting it with the old baseline.
    bool committed = false;
    pxr::SdfLayerRefPtr committed_root;
    if (session->auto_commit && session->stage && has_overrides && !preserve)
    {
        const CommitResult result = CommitOverrides(*session);
        committed = result.status == CommitStatus::Ok;
        if (committed) committed_root = session->stage->GetRootLayer();
        if (!committed)
        {
            preserve = true;
            IDTX_LOG(IDTX_ERROR, "Auto-commit failed for session {} -> '{}': {}", session->id, session->usd_file,
                     result.error);
        }
    }

    // Make data-loss events visible in monitoring before we drop the state.
    if (has_overrides && !committed)
        IDTX_LOG(IDTX_WARN,
                 "Session {} destroyed with uncommitted overrides in sidecar '{}'. "
                 "Changes have NOT been merged back to original stage '{}'.",
                 session->id, session->sidecar_path.string(), session->usd_file);
    if (session->dirty.load(std::memory_order_relaxed))
        IDTX_LOG(IDTX_WARN, "Session {} had in-memory changes not yet flushed to sidecar at teardown.", session->id);

    if (session->stage)
    {
        try
        {
            // Clear the session layer before the last UsdStage refcount goes
            // away. Without this, USD teardown can race with a concurrent
            // SdfLayer::FindOrOpen() on the same on-disk path from the
            // thumbnail worker and hand back a partially-torn-down layer.
            if (auto sl = session->stage->GetSessionLayer())
            {
                sl->Clear();
            }
        }
        catch (const std::exception& e)
        {
            IDTX_LOG(IDTX_WARN, "TeardownSession: failed to clear session layer for {}: {}", session->id, e.what());
        }
        catch (...)
        {
            IDTX_LOG(IDTX_WARN, "TeardownSession: failed to clear session layer for {} (unknown exception).",
                     session->id);
        }
    }

    // Release the stage while no reload can run, so it is never recomposed
    // by one while it is being destroyed.
    session->used_layers.clear();
    session->stage = pxr::UsdStageRefPtr();
    layers.unlock();

    // The reload runs on the layer thread, like a commit's. The job keeps the
    // commit slot until it has finished, so the next commit or upload of the
    // file starts from the reloaded baseline. During shutdown the layer
    // thread still runs: it is stopped only after every teardown.
    if (committed_root)
    {
        PostLayerJob([this, committed_root, label = session->usd_file, commit_slot] {
            ReloadLayerPausingUsers(committed_root, label);
            if (m_thumbnails_) m_thumbnails_->SubmitForStage(m_locator_, label);
        });
    }
    commit_slot.reset();

    // Remove the on-disk sidecar so per-session files do not accumulate after
    // reaping. Best-effort; a failure is logged but not fatal.
    if (!preserve && !session->sidecar_path.empty())
    {
        std::error_code ec;
        if (std::filesystem::exists(session->sidecar_path, ec))
        {
            std::filesystem::remove(session->sidecar_path, ec);
            if (ec)
                IDTX_LOG(IDTX_ERROR, "Failed to remove sidecar '{}': {}", session->sidecar_path.string(), ec.message());
        }
    }
    if (!preserve && session->persistence_policy == "persistent_workspace")
    {
        std::error_code ec;
        std::filesystem::remove(m_sessions_dir_ / (session->id + ".checkpoint.json"), ec);
        if (ec) IDTX_LOG(IDTX_ERROR, "Could not remove ended session checkpoint: {}", ec.message());
    }

    std::unique_lock lk(m_mutex_);
    std::erase(m_closing_, session);
}

// ---------------------------------------------------------------------------
// REST-side API
// ---------------------------------------------------------------------------

std::shared_ptr<Session> SessionManager::Create(const std::string& usd_file, idtx::dto::SessionMode mode,
                                                std::string& out_error, CreateStatus& out_status, bool auto_commit,
                                                const std::string& persistence_policy, const nlohmann::json& metadata)
{
    return OpenSession(usd_file, mode, out_error, out_status, auto_commit, persistence_policy, metadata);
}

std::shared_ptr<Session> SessionManager::OpenSession(const std::string& usd_file, idtx::dto::SessionMode mode,
                                                     std::string& out_error, CreateStatus& out_status, bool auto_commit,
                                                     const std::string& persistence_policy,
                                                     const nlohmann::json& metadata, const nlohmann::json& recovery)
{
    if (persistence_policy != "ephemeral" && persistence_policy != "persistent_workspace")
    {
        out_error = "unknown persistence policy";
        out_status = CreateStatus::StageOpenFailed;
        return nullptr;
    }
    const auto idle_timeout = metadata.value("idle_timeout_seconds", m_idle_timeout_.count());
    const auto ttl = metadata.value("ttl_seconds", std::int64_t{0});
    if (idle_timeout < 0 || idle_timeout > 2592000 || ttl < 0 || ttl > 2592000 ||
        (persistence_policy == "persistent_workspace" &&
         ((metadata.contains("idle_timeout_seconds") && idle_timeout != 0) || ttl != 0)))
    {
        out_error = "invalid expiry policy; persistent workspaces require explicit end";
        out_status = CreateStatus::StageOpenFailed;
        return nullptr;
    }
    std::filesystem::path resolved;
    auto vstatus = m_locator_.Resolve(usd_file, resolved);
    if (vstatus != idtx::utils::UsdFileLocator::Status::Ok)
    {
        out_error =
            std::string("USD file not found or invalid: ") + idtx::utils::UsdFileLocator::StatusToString(vstatus);
        out_status = CreateStatus::FileNotFound;
        IDTX_LOG(IDTX_WARN, "Session creation rejected ({}) for '{}'.",
                 idtx::utils::UsdFileLocator::StatusToString(vstatus), usd_file);
        return nullptr;
    }

    // The session names its file in one spelling, whatever the request used
    // ("./a.usda", "my%20a.usda"), so the handshake, the session description,
    // LayerReloaded and every client agree on it.
    std::string canonical_usd_file;
    if (m_locator_.ToUploadsRelative(resolved, canonical_usd_file) != idtx::utils::UsdFileLocator::Status::Ok)
    {
        canonical_usd_file = usd_file;
    }

    const std::string session_id =
        recovery.is_null() ? idtx::utils::GenerateUuidV4() : recovery.at("session_id").get<std::string>();
    const std::filesystem::path sidecar_path = m_sessions_dir_ / (session_id + ".usda");

    // The source content and its revision must describe the same baseline.
    // Uploads/commits hold this slot through reload, so opening a workspace
    // cannot pair a cached old layer with the revision of a newly written file.
    const auto baseline_slot = AcquireFileWriteSlot(kCommitTimeout);
    if (!baseline_slot)
    {
        out_error = "source publication is still in progress";
        out_status = CreateStatus::StageOpenFailed;
        return nullptr;
    }

    // The root layer, and every layer the stage composes, may already be in
    // use by other stages. Held until the session is registered, so a reload
    // either finds it with its used layers or happens entirely before it
    // opened anything. Declared first so it outlives the local handles.
    std::shared_lock layers(idtx::concurrency::SharedLayers());

    // Open the root layer and a named sidecar layer, then open the stage with
    // the sidecar as its session layer. The sidecar IS the composition's
    // override layer: all client edits (authored into the session layer via
    // TransformDispatcher) land in this on-disk file, so persistence is a
    // plain SdfLayer::Save() and a crashed/restarted session resumes simply by
    // re-opening the same sidecar. If a sidecar from a previous run exists we
    // reopen it (state resume); otherwise we create a fresh one.
    pxr::SdfLayerRefPtr root_layer = pxr::SdfLayer::FindOrOpen(resolved.string());
    if (!root_layer)
    {
        out_error = "Failed to open USD root layer";
        out_status = CreateStatus::StageOpenFailed;
        IDTX_LOG(IDTX_ERROR, "SdfLayer::FindOrOpen returned null for '{}'.", resolved.string());
        return nullptr;
    }

    if (metadata.value("profile", "legacy") == "embedded-v1")
    {
        out_error = EmbeddedLayerEligibility(root_layer, m_locator_);
        if (!out_error.empty())
        {
            out_status = CreateStatus::StageOpenFailed;
            return nullptr;
        }
    }
    if (metadata.value("profile", "legacy") == "legacy" && !LegacyLayerAllowed(root_layer, m_locator_))
    {
        out_error = "incompatible_content_policy: legacy composition reaches a managed asset";
        out_status = CreateStatus::StageOpenFailed;
        return nullptr;
    }
    const bool resuming = std::filesystem::exists(sidecar_path);
    pxr::SdfLayerRefPtr sidecar_layer =
        resuming ? pxr::SdfLayer::FindOrOpen(sidecar_path.string()) : pxr::SdfLayer::CreateNew(sidecar_path.string());
    if (!sidecar_layer)
    {
        out_error = "Failed to open session sidecar layer";
        out_status = CreateStatus::StageOpenFailed;
        IDTX_LOG(IDTX_ERROR, "Could not {} sidecar layer '{}'.", resuming ? "reopen" : "create", sidecar_path.string());
        return nullptr;
    }
    if (!recovery.is_null() && !sidecar_layer->ImportFromString(recovery.at("layer").get<std::string>()))
    {
        out_error = "invalid checkpoint layer";
        out_status = CreateStatus::StageOpenFailed;
        return nullptr;
    }
    if (metadata.value("profile", "legacy") == "embedded-v1")
    {
        // Assets may have changed since a reference/payload was checkpointed.
        out_error = EmbeddedCompositionEligibility(sidecar_layer, m_locator_);
        if (!out_error.empty())
        {
            out_status = CreateStatus::StageOpenFailed;
            return nullptr;
        }
    }

    pxr::UsdStageRefPtr stage = pxr::UsdStage::Open(root_layer, sidecar_layer);
    if (!stage)
    {
        out_error = "Failed to open USD stage";
        out_status = CreateStatus::StageOpenFailed;
        IDTX_LOG(IDTX_ERROR, "UsdStage::Open returned null for '{}'.", resolved.string());
        return nullptr;
    }

    // Redirect all subsequent stage authoring (e.g. TransformDispatcher::Apply)
    // to the session layer (the named sidecar) so client edits compose *above*
    // the root layer. This gives us:
    //   1. `SdfLayer::Reload(force=true)` on the root layer (used by
    //      ReloadSharedLayer when a client uploads a replacement file)
    //      does not clobber live session-authored overrides.
    //   2. StageNoticeListener can decide whether the on-disk change is
    //      visible to the client by inspecting the session layer directly.
    //   3. Persistence and resume come for free from the named sidecar.
    stage->SetEditTarget(pxr::UsdEditTarget(stage->GetSessionLayer()));

    auto session = std::make_shared<Session>();
    session->id = session_id;
    session->usd_file = canonical_usd_file;
    session->usd_file_absolute = resolved;
    session->stage = stage;
    session->mode = mode;
    session->auto_commit = auto_commit;
    session->sidecar_path = sidecar_path;
    session->created_at = std::chrono::system_clock::now();
    session->persistence_policy = persistence_policy;
    session->idle_timeout_seconds = persistence_policy == "persistent_workspace" ? 0 : idle_timeout;
    session->ttl_seconds = ttl;
    session->persistence_metadata = metadata;
    session->epoch = idtx::utils::GenerateUuidV4(); // a new incarnation after every restart
    try
    {
        session->collaboration = CollaborationContract::FromMetadata(metadata);
        if (session->collaboration && session->collaboration->mode != mode)
            throw std::invalid_argument("content-policy mode differs from stored session mode");
        session->base_revision = recovery.is_null() ? SessionPersistence::SourceRevision(resolved)
                                                    : recovery.at("base_revision").get<std::string>();
        session->content_revision = SessionPersistence::SourceRevision(resolved);
        if (!recovery.is_null())
        {
            session->server_seq = recovery.at("durable_seq").get<std::uint64_t>();
            session->durable_seq = session->server_seq.load();
            session->operation_evidence.Restore(recovery.value("mutation_evidence", nlohmann::json::object()));
            session->created_at = std::chrono::system_clock::time_point(
                std::chrono::milliseconds(recovery.at("created_at").get<std::int64_t>()));
            for (const auto& saved: recovery.value("operations", nlohmann::json::array()))
            {
                if (session->operations.size() >= 128) break;
                CommitResult result;
                const auto status = saved.value("status", "indeterminate");
                result.status = status == "completed"                 ? CommitStatus::Ok
                                : status == "nothing_to_commit"       ? CommitStatus::NothingToCommit
                                : status == "source_version_conflict" ? CommitStatus::SourceConflict
                                                                      : CommitStatus::WriteFailed;
                result.error = saved.value("error", std::string{});
                if (status == "pending" || status == "indeterminate") result.error = "indeterminate_after_restart";
                result.durable_seq = saved.value("durable_seq", std::uint64_t{0});
                result.source_revision = saved.value("source_revision", std::string{});
                std::promise<CommitResult> promise;
                auto future = promise.get_future().share();
                promise.set_value(std::move(result));
                session->operations.push_back({saved.at("operation_id").get<std::string>(),
                                               saved.at("kind").get<std::string>(),
                                               saved.value("idempotency_key", std::string{}),
                                               saved.value("expected_revision", std::string{}), std::move(future)});
            }
        }
        if (persistence_policy == "persistent_workspace" && !Checkpoint(*session, out_error))
        {
            out_status = CreateStatus::StageOpenFailed;
            return nullptr;
        }
    }
    catch (const std::exception& e)
    {
        out_error = e.what();
        out_status = CreateStatus::StageOpenFailed;
        return nullptr;
    }

    // The handler holds a plain pointer: TeardownSession() waits for the
    // consumer to go idle before the session can be released, so the pointer
    // never outlives a running command.
    session->commands =
        SessionCommandScheduler::Create(m_executor_, [this, raw = session.get()](SessionCommand&& command) {
            ProcessCommand(*raw, std::move(command));
        });

    session->listener = std::make_shared<StageNoticeListener>(this, std::weak_ptr<Session>(session));
    session->listener->Register();
    RefreshUsedLayers(*session);

    {
        std::unique_lock lk(m_mutex_);
        m_sessions_.emplace(session->id, session);
    }

    out_status = CreateStatus::Ok;
    IDTX_LOG(IDTX_INFO, "Created session {} for '{}'{}.", session->id, canonical_usd_file,
             resuming ? " (resumed from sidecar)" : "");
    return session;
}

std::shared_ptr<Session> SessionManager::Get(const std::string& id) const
{
    std::shared_lock lk(m_mutex_);
    auto it = m_sessions_.find(id);
    return it != m_sessions_.end() ? it->second : nullptr;
}

std::vector<std::shared_ptr<Session>> SessionManager::List() const
{
    std::shared_lock lk(m_mutex_);
    std::vector<std::shared_ptr<Session>> result;
    result.reserve(m_sessions_.size());
    for (auto& [id, session]: m_sessions_)
        result.push_back(session);
    return result;
}

bool SessionManager::Exists(const std::string& id) const
{
    std::shared_lock lk(m_mutex_);
    return m_sessions_.find(id) != m_sessions_.end();
}

bool SessionManager::Destroy(const std::string& id)
{
    std::shared_ptr<Session> victim;
    {
        std::unique_lock lk(m_mutex_);
        auto it = m_sessions_.find(id);
        if (it == m_sessions_.end()) return false;
        victim = it->second;
        victim->retain_checkpoint = false;
        m_sessions_.erase(it);
        m_closing_.push_back(victim);
    }

    // Teardown (drain, final commit/flush, warnings, sidecar removal,
    // session-layer clear) runs outside m_mutex_ so the map lock is not held
    // across USD and filesystem work.
    TeardownSession(victim);
    IDTX_LOG(IDTX_INFO, "Destroyed session {}.", id);
    return true;
}

std::vector<std::shared_ptr<Session>> SessionManager::FindByUsdFile(const std::string& usd_file) const
{
    std::vector<std::shared_ptr<Session>> matches;
    std::shared_lock lk(m_mutex_);
    matches.reserve(m_sessions_.size());
    for (const auto& [id, session]: m_sessions_)
    {
        if (session && session->usd_file == usd_file) matches.push_back(session);
    }
    return matches;
}

bool SessionManager::ReloadSharedLayer(const std::string& usd_file, FileWriteSlot hold)
{
    std::filesystem::path resolved;
    if (m_locator_.Resolve(usd_file, resolved) != idtx::utils::UsdFileLocator::Status::Ok)
    {
        IDTX_LOG(IDTX_WARN, "ReloadSharedLayer: cannot resolve '{}'.", usd_file);
        return false;
    }

    // `hold` lives in the job and is released when the job is destroyed,
    // after the reload.
    return PostLayerJob([this, usd_file, path = resolved.string(), hold = std::move(hold)] {
        // Resolved exactly as Create() opens it, so this finds the same
        // layer. The registry lookup is thread-safe, and all reloads run on
        // this thread, so none is in progress.
        const pxr::SdfLayerRefPtr layer = pxr::SdfLayer::Find(path);
        if (!layer)
        {
            IDTX_LOG(IDTX_DEBUG, "ReloadSharedLayer('{}'): no stage has it loaded.", usd_file);
            return;
        }
        ReloadLayerPausingUsers(layer, usd_file);
    });
}

FileWriteSlot SessionManager::AcquireFileWriteSlot(std::chrono::milliseconds timeout)
{
    if (!m_commit_slot_.try_acquire_for(timeout)) return {};
    return FileWriteSlot(m_commit_slot_);
}

bool SessionManager::PostLayerJob(std::function<void()> job)
{
    {
        std::lock_guard lk(m_layer_mutex_);
        if (m_layer_stop_) return false;
        m_layer_jobs_.push_back(std::move(job));
    }
    m_layer_cv_.notify_one();
    return true;
}

void SessionManager::LayerThreadRun()
{
    for (;;)
    {
        std::function<void()> job;
        {
            std::unique_lock lk(m_layer_mutex_);
            m_layer_cv_.wait(lk, [this] { return m_layer_stop_ || !m_layer_jobs_.empty(); });
            if (m_layer_jobs_.empty()) return; // stopped and drained
            job = std::move(m_layer_jobs_.front());
            m_layer_jobs_.pop_front();
        }

        try
        {
            job();
        }
        catch (const std::exception& e)
        {
            IDTX_LOG(IDTX_ERROR, "Layer job threw: {}", e.what());
        }
        catch (...)
        {
            IDTX_LOG(IDTX_ERROR, "Layer job threw an unknown exception.");
        }
    }
}

std::vector<std::shared_ptr<Session>> SessionManager::SessionsUsingLayer(const pxr::SdfLayerHandle& layer) const
{
    std::vector<std::shared_ptr<Session>> users;
    const auto uses = [&layer](const std::shared_ptr<Session>& session) {
        return session &&
               std::find(session->used_layers.begin(), session->used_layers.end(), layer) != session->used_layers.end();
    };

    std::shared_lock lk(m_mutex_);
    for (const auto& [id, session]: m_sessions_)
    {
        (void)id;
        if (uses(session)) users.push_back(session);
    }
    for (const auto& session: m_closing_)
    {
        if (uses(session)) users.push_back(session);
    }
    return users;
}

void SessionManager::RefreshUsedLayers(Session& session)
{
    // Value clips are deliberately not listed. Clip files only supply time
    // samples, are opened lazily on the first time-sampled read, and are not
    // subscribed to by the stage, so a reload of one neither recomposes the
    // stage nor notifies its listener. Sessions currently read values only at
    // UsdTimeCode::Default(), which never opens a clip file, so no consumer
    // ever reads a clip file a reload could rewrite. The thumbnail renderer
    // may read clips, but holds SharedLayers() for the whole render.
    //
    // Supporting time-sampled reads in sessions (playback, scrubbing) would
    // need:
    //  - includeClipLayers=true here, and a refresh after every command that
    //    may resolve time-sampled values, since that is when clips open. Such
    //    commands then change the used layers and, like payload and
    //    active-state changes, must take SharedLayers() in ProcessCommand.
    //  - Explicit change propagation after reloading a clip file: the stage
    //    is not notified, so the listener sends nothing, and affected clients
    //    must be told some other way (for example re-broadcast or refetch).
    session.used_layers =
        session.stage ? session.stage->GetUsedLayers(/*includeClipLayers=*/false) : pxr::SdfLayerHandleVector{};
}

bool SessionManager::ReloadLayerPausingUsers(const pxr::SdfLayerHandle& layer, const std::string& requested_usd_file)
{
    if (!layer) return false;

    // Named after the file itself, not after how the caller spelled it, so
    // LayerReloaded matches what every client resolved.
    std::string usd_file;
    if (m_locator_.ToUploadsRelative(layer->GetRealPath(), usd_file) != idtx::utils::UsdFileLocator::Status::Ok)
    {
        usd_file = requested_usd_file;
    }

    // Exclusive: no stage is being created and no session is adding or
    // dropping layers, so the used-layer lists read below are complete.
    std::unique_lock layers(idtx::concurrency::SharedLayers());

    // Only these sessions' stages compose the layer and are recomposed by
    // the reload; every other session keeps running. Pause() returns once
    // their running command, if any, has finished. No command waits on
    // anything, so that is bounded by one command.
    const std::vector<std::shared_ptr<Session>> users = SessionsUsingLayer(layer);
    std::vector<const Session*> paused;
    paused.reserve(users.size());
    for (const auto& session: users)
    {
        if (session->commands) session->commands->Pause();
        paused.push_back(session.get());
    }

    bool ok = false;
    try
    {
        // Every stage using the layer recomposes and runs its listener on
        // this thread when the change block closes, inside this scope.
        AuthoringContext context;
        context.reload = true;
        context.paused = &paused;
        const AuthoringScope authoring(context);
        pxr::SdfChangeBlock block;
        ok = layer->Reload(/*force=*/true);
    }
    catch (const std::exception& e)
    {
        IDTX_LOG(IDTX_ERROR, "SdfLayer::Reload threw for '{}': {}", usd_file, e.what());
    }

    if (ok)
    {
        for (const auto& session: users)
        {
            // A session's own edits of a prim the file no longer has are
            // dropped. Its notices belong to this reload, so they run under
            // the same context.
            try
            {
                AuthoringContext context;
                context.reload = true;
                context.paused = &paused;
                const AuthoringScope authoring(context);
                pxr::SdfChangeBlock block;
                if (!session->collaboration && session->persistence_policy != "persistent_workspace" &&
                    DropSpecsOfRemovedPrims(*session) > 0)
                    session->dirty.store(true, std::memory_order_relaxed);
            }
            catch (const std::exception& e)
            {
                IDTX_LOG(IDTX_ERROR, "Session {}: dropping edits of prims removed by '{}' threw: {}", session->id,
                         usd_file, e.what());
            }

            if (session->usd_file == usd_file)
            {
                std::lock_guard lock(session->persistence_mutex);
                try
                {
                    session->content_revision = SessionPersistence::SourceRevision(session->usd_file_absolute);
                }
                catch (const std::exception& error)
                {
                    session->content_revision.clear();
                    IDTX_LOG(IDTX_ERROR, "Cannot identify reloaded source revision: {}", error.what());
                }
            }
            AnnounceLayerReloaded(*session, usd_file);
        }
    }

    // The reload may have added or removed sublayers, references or payloads.
    for (const auto& session: users)
        RefreshUsedLayers(*session);

    layers.unlock();
    for (const auto& session: users)
    {
        if (session->commands) session->commands->Resume();
    }

    if (ok)
        IDTX_LOG(IDTX_INFO, "Reloaded layer '{}' ({} session(s) paused).", usd_file, users.size());
    else
        IDTX_LOG(IDTX_DEBUG, "SdfLayer::Reload reported no change for '{}'.", usd_file);
    return ok;
}

void SessionManager::AnnounceLayerReloaded(Session& session, const std::string& usd_file)
{
    // The session's version after the reload, including what its listener
    // recorded for it. Nothing else advances it while the session is paused.
    const std::uint64_t seq = session.server_seq.load();

    idtxcore::BaseMessage msg;
    msg.set_session_id(session.id);
    msg.set_server_seq(seq);
    if (session.collaboration) msg.set_epoch(session.epoch);
    auto* reloaded = msg.mutable_layer_reloaded();
    reloaded->set_usd_path(usd_file);
    reloaded->set_usd_uri(DownloadUri(usd_file));
    std::string payload;
    if (!msg.SerializeToString(&payload)) return;

    // No snapshot is pushed: a client asks for one once it has rebuilt its
    // stage, so the snapshot never arrives while it is still reloading.
    std::shared_lock lk(session.clients_mutex);
    for (const auto& [id, conn]: session.clients)
    {
        if (session.collaboration && !session.collaboration->Authorize(id, "read")) continue;
        conn->send_binary(payload);
        session.versions.RecordSent(id, seq);
    }
}

// ---------------------------------------------------------------------------
// Websocket-side API
// ---------------------------------------------------------------------------

SessionManager::AttachStatus SessionManager::AttachClient(const std::string& session_id,
                                                          const ConnectionId connection_id,
                                                          crow::websocket::connection* conn)
{
    auto session = Get(session_id);
    if (!session)
    {
        IDTX_LOG(IDTX_WARN, "AttachClient: unknown session {}.", session_id);
        return AttachStatus::UnknownSession;
    }
    std::unique_lock lk(session->clients_mutex);
    if (session->mode == idtx::dto::SessionMode::SingleEdit && !session->clients.empty())
    {
        IDTX_LOG(IDTX_WARN, "AttachClient: rejecting second editor on single_edit session {}.", session_id);
        return AttachStatus::SingleEditBusy;
    }
    session->clients.insert_or_assign(connection_id, conn);
    session->empty_since.reset();
    IDTX_LOG(IDTX_INFO, "Client attached to session {} (now {} clients).", session_id, session->clients.size());
    return AttachStatus::Ok;
}

bool SessionManager::IsSingleEditBusy(const std::string& session_id) const
{
    auto session = Get(session_id);
    if (!session) return false;
    if (session->mode != idtx::dto::SessionMode::SingleEdit) return false;
    std::shared_lock lk(session->clients_mutex);
    return !session->clients.empty();
}

void SessionManager::DetachClient(Session& session, ConnectionId connection_id)
{
    std::unique_lock lk(session.clients_mutex);
    session.clients.erase(connection_id);
    if (session.clients.empty()) session.empty_since = std::chrono::steady_clock::now();
    IDTX_LOG(IDTX_INFO, "Client detached from session {} (now {} clients).", session.id, session.clients.size());
}

// ---------------------------------------------------------------------------
// Command submission
// ---------------------------------------------------------------------------

SessionManager::SubmitStatus SessionManager::Submit(Session& session, SessionCommand command)
{
    if (!session.commands) return SubmitStatus::SessionClosing;
    return ToSubmitStatus(session.commands->TrySubmit(std::move(command)));
}

SessionManager::SubmitStatus SessionManager::SubmitPriority(Session& session, SessionCommand command)
{
    if (!session.commands) return SubmitStatus::SessionClosing;
    return ToSubmitStatus(session.commands->TrySubmitPriority(std::move(command)));
}

SessionManager::SubmitStatus SessionManager::SubmitTransformCommand(
    const std::string& session_id, std::unique_ptr<const idtxcore::TransformUpdate> update, ConnectionId origin,
    std::uint64_t request_id, std::uint64_t base_seq) const
{
    auto session = Get(session_id);
    if (!session)
    {
        IDTX_LOG(IDTX_WARN, "SubmitTransformCommand: unknown session {}.", session_id);
        return SubmitStatus::UnknownSession;
    }
    if (!update) return SubmitStatus::Accepted; // nothing to apply

    const auto status = Submit(*session, TransformCommand(std::move(update), origin, request_id, base_seq));
    if (status == SubmitStatus::QueueFull)
    {
        IDTX_LOG(IDTX_WARN, "Session {} command queue is full; rejecting update.", session_id);
    }
    return status;
}

void SessionManager::SubmitCorrectionCommand(const std::string& session_id, ConnectionId connection_id,
                                             std::shared_ptr<PendingCorrection> request) const
{
    if (!request) return;
    auto session = Get(session_id);
    if (!session) return;

    // One queued correction per request is enough: it reads the state when it
    // runs, which covers every rejection before that.
    if (request->queued.exchange(true)) return;

    const auto status = SubmitPriority(*session, CorrectionCommand{connection_id, request});
    if (status != SubmitStatus::Accepted)
    {
        request->queued.store(false);
        if (status == SubmitStatus::QueueFull)
            IDTX_LOG(IDTX_WARN, "Session {}: correction queue is full; dropping correction for '{}'.", session_id,
                     request->prim_path);
    }
}

SessionManager::SubmitStatus SessionManager::SubmitJoinSnapshotCommand(const std::string& session_id,
                                                                       ConnectionId connection_id)
{
    auto session = Get(session_id);
    if (!session) return SubmitStatus::UnknownSession;
    return Submit(*session, SnapshotCommand{connection_id, /*request_id=*/0});
}

SessionManager::SubmitStatus SessionManager::SubmitSnapshotRequestCommand(const std::string& session_id,
                                                                          ConnectionId connection_id,
                                                                          std::uint64_t request_id)
{
    auto session = Get(session_id);
    if (!session) return SubmitStatus::UnknownSession;
    return Submit(*session, SnapshotCommand{connection_id, request_id});
}

SessionManager::SubmitStatus SessionManager::SubmitCreatePrimCommand(const std::string& session_id,
                                                                     idtxcore::CreatePrimRequest request,
                                                                     ConnectionId origin,
                                                                     std::uint64_t request_id) const
{
    auto session = Get(session_id);
    if (!session)
    {
        IDTX_LOG(IDTX_WARN, "SubmitCreatePrimCommand: unknown session {}.", session_id);
        return SubmitStatus::UnknownSession;
    }

    CreatePrimCommand command(std::make_unique<const idtxcore::CreatePrimRequest>(std::move(request)), origin,
                              request_id);

    const auto status = Submit(*session, std::move(command));
    if (status == SubmitStatus::QueueFull)
    {
        IDTX_LOG(IDTX_WARN, "Session {} command queue is full; rejecting prim creation.", session_id);
    }
    return status;
}

SessionManager::SubmitStatus SessionManager::SubmitSetPrimActiveCommand(const std::string& session_id,
                                                                        std::string prim_path, bool active,
                                                                        ConnectionId origin,
                                                                        std::uint64_t request_id) const
{
    auto session = Get(session_id);
    if (!session)
    {
        IDTX_LOG(IDTX_WARN, "SubmitSetPrimActiveCommand: unknown session {}.", session_id);
        return SubmitStatus::UnknownSession;
    }

    SetPrimActiveCommand command;
    command.prim_path = std::move(prim_path);
    command.active = active;
    command.origin = origin;
    command.request_id = request_id;

    const auto status = Submit(*session, std::move(command));
    if (status == SubmitStatus::QueueFull)
    {
        IDTX_LOG(IDTX_WARN, "Session {} command queue is full; rejecting prim active-state change.", session_id);
    }
    return status;
}

SessionManager::SubmitStatus SessionManager::SubmitSetPrimAttributesCommand(
    const std::string& session_id,
    const idtxcore::SetPrimAttributesRequest& request,
    ConnectionId origin,
    std::uint64_t request_id) const
{
    auto session = Get(session_id);
    if (!session)
    {
        IDTX_LOG(IDTX_WARN, "SubmitSetPrimAttributesCommand: unknown session {}.", session_id);
        return SubmitStatus::UnknownSession;
    }

    // Budget check BEFORE copying/queuing: the scheduler is bounded
    // by command count, not payload bytes.
    if (AttributeRequestExceedsBudget(request))
    {
        IDTX_LOG(IDTX_WARN,
                 "Session {}: attribute request exceeds admission budget; rejecting.", session_id);
        return SubmitStatus::RequestTooLarge;
    }

    SetPrimAttributesCommand command(
        std::make_unique<const idtxcore::SetPrimAttributesRequest>(request), origin, request_id);

    const auto status = Submit(*session, std::move(command));
    if (status == SubmitStatus::QueueFull)
    {
        IDTX_LOG(IDTX_WARN, "Session {} command queue is full; rejecting attribute batch.",
                 session_id);
    }
    return status;
}

SessionManager::SubmitStatus SessionManager::SubmitSetPrimApiSchemasCommand(
    const std::string& session_id,
    const idtxcore::SetPrimApiSchemasRequest& request,
    ConnectionId origin,
    std::uint64_t request_id) const
{
    auto session = Get(session_id);
    if (!session) return SubmitStatus::UnknownSession;
    if (ApiSchemaRequestExceedsBudget(request)) return SubmitStatus::RequestTooLarge;
    return Submit(*session, SetPrimApiSchemasCommand(
        std::make_unique<const idtxcore::SetPrimApiSchemasRequest>(request), origin, request_id));
}

// ---------------------------------------------------------------------------
// Command processing (runs on the session's consumer)
// ---------------------------------------------------------------------------

void SessionManager::ProcessCommand(Session& session, SessionCommand&& command)
{
    try
    {
        // Creating a reference/payload prim (a CreatePrimCommand whose request
        // is PRIM_TYPE_REF — the way a new ref/payload prim enters the stage and
        // its session layer), and an active-state change (which prunes or
        // restores a subtree together with whatever it references), starts or
        // stops using layers, so it must not overlap a reload, which decides
        // from used_layers which sessions to pause. A worker never waits for
        // that: while a reload runs or waits, the command is handed back and
        // the session stays paused until the reload has released the lock.
        // Every other command only works on layers its stage already uses,
        // and a reload of one of those pauses this session instead.
        std::shared_lock<idtx::concurrency::SharedLayerLock> layers;
        // Only the commands checked here will make the scheduler try to take the lock.
        const auto* create_prim = std::get_if<CreatePrimCommand>(&command);
        const bool creates_ref =
            create_prim && create_prim->request && create_prim->request->type() == idtxcore::PRIM_TYPE_REF;
        if (creates_ref || std::holds_alternative<SetPrimActiveCommand>(command))
        {
            const std::weak_ptr<SessionCommandScheduler> scheduler = session.commands;
            if (!idtx::concurrency::SharedLayers().try_lock_shared_or_notify([scheduler] {
                    if (auto resumed = scheduler.lock()) resumed->Resume();
                }))
            {
                // Commands for which the scheduler needs the lock but cannot have it yet are deferred.
                session.commands->DeferCurrent(std::move(command));
                return;
            }
            // Transfer ownership of the lock without another lock attempt (std::adopt_lock) to layers,
            // so it is not locked again later, until layers is destroyed.
            // std::shared_lock RAII ensures the lock is released at the end of this try block,
            // when layers is destroyed, i.e. after the command has been handled.
            // Fwiw: If the handler below throws, the same destructor runs during stack unwinding,
            // before control reaches the catch block.
            layers = std::shared_lock(idtx::concurrency::SharedLayers(), std::adopt_lock);
        }

        AuthoringContext context;
        context.session = &session;
        bool execute = true;
        std::visit(
            [&](auto& cmd) {
                using T = std::decay_t<decltype(cmd)>;
                if constexpr (std::is_same_v<T, TransformCommand> || std::is_same_v<T, CreatePrimCommand> ||
                              std::is_same_v<T, SetPrimActiveCommand> || std::is_same_v<T, SetPrimAttributesCommand> ||
                              std::is_same_v<T, SetPrimApiSchemasCommand>)
                {
                    context.origin = cmd.origin;
                    context.request_id = cmd.request_id;
                    if (!session.collaboration) return;
                    std::string operation, path, fingerprint;
                    if constexpr (std::is_same_v<T, TransformCommand>)
                    {
                        operation = "transform";
                        path = cmd.update->prim_path();
                        fingerprint = operation + std::to_string(cmd.base_seq) + cmd.update->SerializeAsString();
                    }
                    else if constexpr (std::is_same_v<T, CreatePrimCommand>)
                    {
                        operation = "create";
                        path = cmd.request->parent_path();
                        fingerprint = operation + cmd.request->SerializeAsString();
                    }
                    else if constexpr (std::is_same_v<T, SetPrimActiveCommand>)
                    {
                        operation = "active";
                        path = cmd.prim_path;
                        fingerprint = operation + path + (cmd.active ? "1" : "0");
                    }
                    else
                    {
                        operation = std::is_same_v<T, SetPrimApiSchemasCommand> ? "api_schemas" : "attributes";
                        path = cmd.request->prim_path();
                        fingerprint = operation + cmd.request->SerializeAsString();
                    }
                    const auto reject = [&](const std::string& error) {
                        if constexpr (std::is_same_v<T, SetPrimAttributesCommand>)
                            SendSetPrimAttributesAck(
                                session, cmd.origin, cmd.request_id, path, session.server_seq.load(),
                                AllFailed(*cmd.request, error == "permission_denied"
                                                             ? idtxcore::ATTRIBUTE_FAILURE_PERMISSION_DENIED
                                                             : idtxcore::ATTRIBUTE_FAILURE_CONTENT_POLICY));
                        else if constexpr (std::is_same_v<T, SetPrimApiSchemasCommand>)
                            SendSetPrimApiSchemasAck(
                                session, cmd.origin, cmd.request_id, path, session.server_seq.load(),
                                ApiSchemaDispatcher::AllFailed(
                                    *cmd.request, error == "permission_denied"
                                                      ? idtxcore::API_SCHEMA_FAILURE_PERMISSION_DENIED
                                                      : idtxcore::API_SCHEMA_FAILURE_CONTENT_POLICY,
                                    error));
                        else
                            SendAck(session, cmd.origin, cmd.request_id, false, error.c_str());
                        execute = false;
                    };
                    std::string error;
                    if (!session.collaboration->AuthorizeMutation(cmd.origin, operation, path, error))
                    {
                        reject(error);
                        return;
                    }
                    const auto member = session.collaboration->MembershipFor(cmd.origin);
                    if (!member)
                    {
                        reject("permission_denied");
                        return;
                    }
                    session.operation_evidence.PruneWatermarks(
                        [&](const std::string& id) { return session.collaboration->LiveMembership(id); });
                    const auto evidence =
                        session.operation_evidence.Begin(member->id, cmd.request_id, fingerprint, member->principal);
                    if (evidence.status != OperationEvidence::Status::New)
                    {
                        execute = false;
                        if (evidence.status == OperationEvidence::Status::Replay)
                        {
                            idtxcore::BaseMessage replay;
                            replay.set_session_id(session.id);
                            replay.set_request_id(cmd.request_id);
                            replay.set_server_seq(session.server_seq.load());
                            replay.set_epoch(session.epoch);
                            replay.set_origin_membership_id(member->id);
                            auto* receipt = replay.mutable_mutation_receipt();
                            receipt->set_status(evidence.frames.empty() ? "indeterminate" : "retained");
                            for (const auto& frame: evidence.frames)
                                receipt->add_canonical_frames(frame);
                            SendToConnection(session, cmd.origin, replay.SerializeAsString());
                        }
                        else
                            reject(evidence.status == OperationEvidence::Status::Expired   ? "result_expired"
                                   : evidence.status == OperationEvidence::Status::Invalid ? "request_id_required"
                                                                                           : "request_id_reused");
                        return;
                    }
                    // Rejected outcomes also need bounded durable evidence; this
                    // schedules a checkpoint without advancing the scene sequence.
                    if (session.persistence_policy == "persistent_workspace") session.dirty.store(true);
                    if (!PlainPrimPath(path))
                    {
                        reject("invalid_path");
                        return;
                    }
                    if constexpr (std::is_same_v<T, CreatePrimCommand>)
                    {
                        // Reference fields belong only to reference/payload prims.
                        // Asset resolution and dependency checks run before authoring.
                        if ((cmd.request->type() != idtxcore::PRIM_TYPE_REF &&
                             (cmd.request->has_reference_path() || cmd.request->has_ref_type())) ||
                            (cmd.request->has_ref_type() && !idtxcore::PrimRefType_IsValid(cmd.request->ref_type())))
                        {
                            reject("invalid_reference");
                            return;
                        }
                        if (!BoundedNumbers(*cmd.request))
                        {
                            reject("invalid_value");
                            return;
                        }
                        // Initial attributes are atomic with the creation and
                        // obey the same data profile as later attribute edits.
                        for (const auto& attribute: cmd.request->attributes())
                        {
                            if (!session.collaboration->PropertyAllowed(attribute.name()) ||
                                attribute.type_name() == "asset")
                            {
                                reject("invalid_attribute");
                                return;
                            }
                        }
                        std::set<pxr::SdfPath> paths;
                        for (const auto& layer: {session.stage->GetRootLayer(), session.stage->GetSessionLayer()})
                            layer->Traverse(pxr::SdfPath::AbsoluteRootPath(), [&](const pxr::SdfPath& p) {
                                if (p.IsPrimPath()) paths.insert(p);
                            });
                        if (paths.size() >= session.collaboration->max_prim_count)
                        {
                            reject("prim_quota");
                            return;
                        }
                    }
                    else if constexpr (std::is_same_v<T, TransformCommand>)
                    {
                        if (!BoundedNumbers(*cmd.update))
                        {
                            reject("invalid_value");
                            return;
                        }
                    }
                }
                else if constexpr (std::is_same_v<T, SnapshotCommand> || std::is_same_v<T, CorrectionCommand>)
                {
                    if (session.collaboration && !session.collaboration->Authorize(cmd.connection, "read"))
                        execute = false;
                }
            },
            command);
        if (!execute) return;
        const AuthoringScope authoring(context);
        std::visit([this, &session](auto& cmd) { HandleCommand(session, cmd); }, command);
    }
    catch (const std::exception& e)
    {
        IDTX_LOG(IDTX_ERROR, "Command failed in session {}: {}", session.id, e.what());
    }
    catch (...)
    {
        IDTX_LOG(IDTX_ERROR, "Command failed in session {} (unknown exception).", session.id);
    }
}

void SessionManager::HandleCommand(Session& session, TransformCommand& command)
{
    const std::string& prim_path = command.update->prim_path();

    // An update made on an outdated state is rejected before the stage is
    // touched. No correction follows: for a stale update the newer state was
    // already sent to the client, and an invalid base is a client bug.
    switch (session.versions.CheckUpdate(command.origin, prim_path, command.base_seq))
    {
    case UpdateBaseStatus::Stale:
        IDTX_LOG(IDTX_DEBUG, "Session {}: stale update of '{}' (base {}).", session.id, prim_path, command.base_seq);
        SendAck(session, command.origin, command.request_id, false, "stale");
        return;
    case UpdateBaseStatus::InvalidBase:
        IDTX_LOG(IDTX_WARN, "Session {}: update of '{}' has base {}, which was never sent to the client.", session.id,
                 prim_path, command.base_seq);
        SendAck(session, command.origin, command.request_id, false, "invalid_base");
        return;
    case UpdateBaseStatus::Current:
        break;
    }

    bool ok = false;
    try
    {
        // Lets the listener suppress the echo back to the origin.
        AuthoringContext context;
        context.session = &session;
        context.origin = command.origin;
        context.request_id = command.request_id;
        const AuthoringScope authoring(context);
        ok = TransformDispatcher::Apply(session.stage, *command.update);
    }
    catch (const std::exception& e)
    {
        IDTX_LOG(IDTX_ERROR, "TransformUpdate threw in session {}: {}", session.id, e.what());
    }

    // Mark the session dirty so the SessionFlusher persists the session layer
    // to its sidecar on its next tick.
    if (ok) session.dirty.store(true, std::memory_order_relaxed);

    // The Ack is sent after the broadcasts triggered by this update, and its
    // server_seq reflects the state after the update.
    SendAck(session, command.origin, command.request_id, ok, "apply_failed");

    // The client already shows its update. The prim is unchanged, so tell the
    // client what the server has instead.
    if (!ok) SendCorrection(session, command.origin, prim_path);
}

void SessionManager::HandleCommand(Session& session, CreatePrimCommand& command)
{
    if (!session.stage || !command.request)
    {
        SendAck(session, command.origin, command.request_id, false, "apply_failed");
        return;
    }

    const idtxcore::CreatePrimRequest& req = *command.request;
    if (req.type() == idtxcore::PRIM_TYPE_REF)
    {
        ReferencePathResolver::Resolved resolved;
        if (ReferencePathResolver::Resolve(req.reference_path(), m_locator_.GetRoot(), session.stage->GetRootLayer(),
                                           resolved) != ReferencePathResolver::Status::Ok)
        {
            SendAck(session, command.origin, command.request_id, false, "invalid_reference");
            return;
        }
        if (session.collaboration)
        {
            const auto error = EmbeddedAssetsEligibility({resolved.authored_asset}, m_locator_);
            if (!error.empty())
            {
                SendAck(session, command.origin, command.request_id, false, error.c_str());
                return;
            }
        }
        else if (!LegacyLayerAllowed(pxr::SdfLayer::FindOrOpen(resolved.authored_asset), m_locator_))
        {
            SendAck(session, command.origin, command.request_id, false, "incompatible_content_policy");
            return;
        }
    }

    // Author the prim. current_origin is set for consistency with the transform
    // path; create_in_progress makes the TfNotice listener skip the resync this
    // authoring fires, because the creation is broadcast explicitly below.
    CreatedPrim created;
    pxr::SdfLayerRefPtr backup;
    if (session.collaboration)
    {
        backup = pxr::SdfLayer::CreateAnonymous();
        backup->TransferContent(session.stage->GetSessionLayer());
    }
    PrimDispatcher::CreatePrimStatus status = PrimDispatcher::CreatePrimStatus::Failed;
    try
    {

        AuthoringContext context;
        context.session = &session;
        context.origin = command.origin;
        context.creating = true;
        const AuthoringScope authoring(context);
        status = PrimDispatcher::Create(session.stage, req, m_locator_.GetRoot(), created);
        if (backup && (status != PrimDispatcher::CreatePrimStatus::Ok ||
                       ((req.has_seperate() || req.has_matrix()) && !created.has_transform)))
        {
            session.stage->GetSessionLayer()->TransferContent(backup);
            if (status == PrimDispatcher::CreatePrimStatus::Ok)
                status = PrimDispatcher::CreatePrimStatus::Failed;
        }
    }
    catch (const std::exception& e)
    {
        IDTX_LOG(IDTX_ERROR, "CreatePrim threw in session {}: {}", session.id, e.what());
    }

    // Regardless of the outcome of a reference/payload prim authoring, we refresh the shared layers as safety net.
    // This ensures the usd layers are always up-to-date. Still under SharedLayers(), so no reload reads the list
    // meanwhile.
    if (req.type() == idtxcore::PRIM_TYPE_REF) RefreshUsedLayers(session);

    if (status != PrimDispatcher::CreatePrimStatus::Ok)
    {
        // Bad type, a missing/forbidden parent (including gprim nesting), or an
        // invalid/unresolvable reference path.
        SendAck(session, command.origin, command.request_id, false, PrimDispatcher::CreatePrimStatusToString(status));
        return;
    }

    session.dirty.store(true, std::memory_order_relaxed);

    // One state version for the creation, stamped on the broadcast and the Ack.
    const std::uint64_t seq = session.server_seq.fetch_add(1) + 1;
    session.versions.RecordChange(created.prim_path, seq, command.origin);

    // It's required to broadcast the prim creation back to all clients, even the one, the command
    // was initiated by, as the prims are required to be created on the server first. The client
    // follows and only creates based on this message. The local transform is echoed verbatim so
    // clients can place the prim themselves — but only when it was actually authored; a transform
    // that could not be applied (prim not xformable) is dropped by SerializeCreatePrimBroadcast.
    idtxcore::CreatePrimRequest canonical = req;
    if (session.collaboration && created.has_transform)
    {
        idtxcore::SeparateTransform separate;
        idtxcore::Matrix4dTransform matrix;
        bool use_matrix = false;
        const auto spec = session.stage->GetSessionLayer()->GetPrimAtPath(pxr::SdfPath(created.prim_path));
        if (TransformDispatcher::ReadAuthoredLocalTransform(spec, separate, matrix, use_matrix))
        {
            if (use_matrix)
                *canonical.mutable_matrix() = matrix;
            else
                *canonical.mutable_seperate() = separate;
        }
    }
    const std::string payload =
        SerializeCreatePrimBroadcast(session, req.parent_path(), req.type(), created, seq, &canonical);
    BroadcastToAll(session, payload, seq);

    // Ack after the broadcast; SendAck stamps the current server_seq (== seq).
    SendAck(session, command.origin, command.request_id, true, nullptr);

    IDTX_LOG(IDTX_INFO, "Session {}: created '{}' under '{}'.", session.id, created.prim_path, req.parent_path());
}

void SessionManager::HandleCommand(Session& session, SetPrimActiveCommand& command)
{
    if (!session.stage)
    {
        SendAck(session, command.origin, command.request_id, false, "apply_failed");
        return;
    }

    // Author the active flag. The origin is set for consistency with the
    // other authoring paths; `setting_active` makes the TfNotice listener
    // skip the resync this fires, because the change is announced explicitly
    // with a SetPrimActiveBroadcast below (an inactive prim is still readable,
    // so without it the generic path would broadcast a stale transform).
    PrimDispatcher::SetActiveStatus status = PrimDispatcher::SetActiveStatus::Failed;
    try
    {
        AuthoringContext context;
        context.session = &session;
        context.origin = command.origin;
        context.setting_active = true;
        const AuthoringScope authoring(context);
        status = PrimDispatcher::SetActive(session.stage, command.prim_path, command.active);
    }
    catch (const std::exception& e)
    {
        IDTX_LOG(IDTX_ERROR, "SetPrimActive threw in session {}: {}", session.id, e.what());
    }

    // Deactivating prunes the prim's subtree, with every layer it references
    // or payloads, from the composed stage; reactivating composes them again,
    // opening them through the shared registry. A reload has to find this
    // session for each layer it now uses; still under SharedLayers() (see
    // ProcessCommand()), so no reload reads the list meanwhile.
    RefreshUsedLayers(session);

    switch (status)
    {
    case PrimDispatcher::SetActiveStatus::InvalidPath:
    case PrimDispatcher::SetActiveStatus::NotFound:
        SendAck(session, command.origin, command.request_id, false, "unknown_prim");
        return;
    case PrimDispatcher::SetActiveStatus::NotDeletable:
        SendAck(session, command.origin, command.request_id, false, "not_deletable");
        return;
    case PrimDispatcher::SetActiveStatus::Failed:
        SendAck(session, command.origin, command.request_id, false, "apply_failed");
        return;
    case PrimDispatcher::SetActiveStatus::AlreadyInState:
        // Idempotent: the prim already had the requested state, so there is
        // nothing to broadcast. Ack ok with the current (unchanged) seq.
        SendAck(session, command.origin, command.request_id, true, nullptr);
        return;
    case PrimDispatcher::SetActiveStatus::Ok:
        break;
    }

    session.dirty.store(true, std::memory_order_relaxed);

    // One state version for the change, stamped on the broadcast and the Ack.
    const std::uint64_t seq = session.server_seq.fetch_add(1) + 1;
    session.versions.RecordChange(command.prim_path, seq, command.origin);

    const std::string payload = SerializeSetPrimActiveBroadcast(session, command.prim_path, command.active, seq);
    BroadcastToAll(session, payload, seq);

    SendAck(session, command.origin, command.request_id, true, nullptr);

    IDTX_LOG(IDTX_INFO, "Session {}: set active={} on '{}'.", session.id, command.active, command.prim_path);
}

void SessionManager::HandleCommand(Session& session, SetPrimAttributesCommand& command)
{
    const std::string prim_path = command.request ? command.request->prim_path() : std::string();

    if (!session.stage || !command.request)
    {
        // Pre-authoring failure: attempt an all-failed NOT_AUTHORABLE ack.
        SendSetPrimAttributesAck(session, command.origin, command.request_id, prim_path, session.server_seq.load(),
                                 command.request
                                     ? AllFailed(*command.request, idtxcore::ATTRIBUTE_FAILURE_NOT_AUTHORABLE)
                                     : std::vector<idtxcore::AttributeError>{});
        return;
    }

    const idtxcore::SetPrimAttributesRequest& req = *command.request;

    AttributeDispatcher::AuthoringResult result;
    idtxcore::SetPrimAttributesRequest permitted = req;
    std::vector<idtxcore::AttributeError> policy_failures;
    if (session.collaboration)
    {
        permitted.clear_attributes();
        for (const auto& attribute: req.attributes())
        {
            if (!session.collaboration->PropertyAllowed(attribute.name()) || attribute.type_name() == "asset" ||
                !BoundedNumbers(attribute))
            {
                idtxcore::AttributeError failure;
                failure.set_name(attribute.name());
                failure.set_reason(idtxcore::ATTRIBUTE_FAILURE_CONTENT_POLICY);
                failure.set_detail("Attribute is outside the session data profile");
                policy_failures.push_back(std::move(failure));
            }
            else
                *permitted.add_attributes() = attribute;
        }
    }
    try
    {
        // setting_attributes makes the StageNoticeListener skip the resync the
        // attribute authoring fires; the authored subset is broadcast below.
        AuthoringContext ctx;
        ctx.session = &session;
        ctx.origin = command.origin;
        ctx.setting_attributes = true;
        const AuthoringScope scope(ctx);
        const auto assets = BuildAssetContext(session, m_locator_.GetRoot());
        result = AttributeDispatcher::Author(session.stage, permitted, assets);
        AppendComputedExtent(session.stage, permitted, assets, result);
    }
    catch (const std::exception& e)
    {
        IDTX_LOG(IDTX_ERROR, "SetPrimAttributes threw in session {}: {}", session.id, e.what());
        SendSetPrimAttributesAck(session, command.origin, command.request_id, prim_path, session.server_seq.load(),
                                 AllFailed(req, idtxcore::ATTRIBUTE_FAILURE_NOT_AUTHORABLE));
        return;
    }

    auto failures = FailuresOf(result);
    failures.insert(failures.end(), policy_failures.begin(), policy_failures.end());
    if (!result.authored_any)
    {
        // Nothing changed (prim-level failure, every per-attribute failed, or an
        // empty no-op): no seq bump, no broadcast. Ack at the unchanged seq,
        // mirroring SetActiveStatus::AlreadyInState.
        SendSetPrimAttributesAck(session, command.origin, command.request_id, prim_path, session.server_seq.load(),
                                 failures);
        return;
    }

    session.dirty.store(true, std::memory_order_relaxed);

    // One server_seq for the batch. Deliberately NO SessionVersions::RecordChange:
    // this changes attribute defaults, not the transform-conflict domain, so it
    // must not stale an in-flight transform (plan D10/§3.3).
    const std::uint64_t seq = session.server_seq.fetch_add(1) + 1;

    // D1: echo the AUTHORED subset to ALL clients (incl. origin), seq-stamped.
    const std::string payload = SerializeSetPrimAttributesBroadcast(session, req.prim_path(), result.attributes, seq);
    if (payload.empty())
    {
        // Post-commit serialization failure: the layer already changed, but the
        // required echo cannot be sent. Per §3.6 a success Ack must not precede
        // its echo, so send nothing; the initiator times out and resnapshots,
        // rebuilding from authoritative state (which now includes these writes).
        IDTX_LOG(IDTX_ERROR,
                 "Session {}: failed to serialize attribute broadcast for '{}' after authoring; "
                 "clients must resnapshot.",
                 session.id, req.prim_path());
        return;
    }
    BroadcastToAll(session, payload, seq);

    // Ack the initiator with ONLY the failures (empty => full success).
    SendSetPrimAttributesAck(session, command.origin, command.request_id, req.prim_path(), seq, failures);

    IDTX_LOG(IDTX_INFO, "Session {}: authored attributes on '{}' (seq {}).", session.id, req.prim_path(), seq);
}

void SessionManager::HandleCommand(Session& session, SetPrimApiSchemasCommand& command)
{
    if (!command.request) return;
    const auto& req = *command.request;
    ApiSchemaDispatcher::AuthoringResult result;
    try
    {
        AuthoringContext context;
        context.session = &session;
        context.origin = command.origin;
        context.setting_api_schemas = true;
        const AuthoringScope scope(context);
        result = ApiSchemaDispatcher::Author(session.stage, req);
    }
    catch (const std::exception& e)
    {
        IDTX_LOG(IDTX_ERROR, "SetPrimApiSchemas threw in session {}: {}", session.id, e.what());
        SendSetPrimApiSchemasAck(session, command.origin, command.request_id, req.prim_path(),
                                session.server_seq.load(), ApiSchemaDispatcher::AllFailed(
                                    req, idtxcore::API_SCHEMA_FAILURE_NOT_AUTHORABLE, e.what()));
        return;
    }

    std::uint64_t seq = session.server_seq.load();
    if (result.authored_any)
    {
        session.dirty.store(true, std::memory_order_relaxed);
        // Schema edits, like attributes, advance the session sequence without
        // changing the transform-conflict domain.
        seq = session.server_seq.fetch_add(1) + 1;
        const auto payload = SerializeSetPrimApiSchemasBroadcast(
            session, req.prim_path(), result.authored, seq);
        if (payload.empty())
        {
            IDTX_LOG(IDTX_ERROR,
                     "Session {}: failed to serialize API-schema broadcast for '{}'; "
                     "clients must resnapshot.", session.id, req.prim_path());
            return;
        }
        BroadcastToAll(session, payload, seq);
    }
    SendSetPrimApiSchemasAck(session, command.origin, command.request_id, req.prim_path(),
                            seq, result.failed);
}

void SessionManager::HandleCommand(Session& session, SnapshotCommand& command)
{
    if (!session.stage) return;
    if (session.collaboration)
    {
        std::lock_guard lock(session.persistence_mutex);
        if (session.content_revision.empty())
        {
            std::shared_lock clients_lock(session.clients_mutex);
            const auto connection = session.clients.find(command.connection);
            if (connection != session.clients.end()) connection->second->close("source_revision_unavailable");
            return;
        }
    }

    const std::uint64_t seq = session.server_seq.load();

    std::vector<std::string> frames;
    bool snapshot_failed = false;
    const pxr::SdfLayerHandle session_layer = session.stage->GetSessionLayer();
    if (session_layer)
    {
        // Gather every prim path with an authored spec in the session
        // (sidecar) layer. These are exactly the prims a late joiner would
        // otherwise miss, since they are absent from the on-disk root file.
        //
        // The whole snapshot is built from the session layer via Sdf, never the
        // composed stage: a soft-deleted prim is pruned from the stage (so its
        // created children are not retrievable there), but every spec still
        // lives in the layer. Reading at the Sdf level lets us replay the full
        // state — including a deleted prim and its subtree — so a later undo is
        // a one-prim active-flag toggle for the late joiner too, with no
        // subtree snapshot needed.
        std::set<pxr::SdfPath> prim_paths;
        session_layer->Traverse(pxr::SdfPath::AbsoluteRootPath(), [&prim_paths](const pxr::SdfPath& p) {
            if (p.IsPrimPath())
                prim_paths.insert(p);
            else if (p.IsPropertyPath())
                prim_paths.insert(p.GetPrimPath());
        });

        // A prim the file no longer defines has no place in the snapshot: the
        // client's copy of the file does not have it either. A reload drops
        // such specs already; this covers a sidecar resumed from disk.
        std::erase_if(prim_paths, [&session](const pxr::SdfPath& p) { return IsRemovedFromStage(session.stage, p); });

        // Late joiners must re-create prims authored into the session layer
        // (they are absent from the on-disk root file a joiner fetches via
        // REST). A session-layer `def` with a built-in type is such a creation;
        // a created-then-deleted prim keeps its def and is replayed too, then
        // deactivated by its active frame below. Emit all creation frames first,
        // ordered ancestor-before-descendant by path depth, so a nested prim's
        // parent exists before it is created. Collect soft-deleted paths as we
        // go; their active frames come last.
        std::vector<std::pair<std::size_t, std::string>> create_frames;
        std::vector<std::pair<std::string, bool>> active_paths;
        for (const auto& p: prim_paths)
        {
            const pxr::SdfPrimSpecHandle spec = session_layer->GetPrimAtPath(p);
            if (!spec) continue;

            if (spec->HasActive()) active_paths.emplace_back(p.GetString(), spec->GetActive());

            if (spec->GetSpecifier() != pxr::SdfSpecifierDef) continue;

            idtxcore::PrimType type = PrimDispatcher::TypeFromName(spec->GetTypeName().GetString());

            CreatedPrim created;
            created.name = p.GetName();
            created.prim_path = p.GetString();

            if (type != idtxcore::PRIM_TYPE_UNSPECIFIED)
            {
                PrimDispatcher::ReadAuthoredDimensions(spec, type, created);
            }
            else
            {
                // A typeless `def` carrying a reference or payload arc is a
                // reference prim (TypeFromName does not recognise it). Replay it
                // as PRIM_TYPE_REF, re-anchoring the authored (sidecar-
                // relative) asset path to the broadcast (root-relative) form.
                // AddReference/AddPayload author into the prepended list by
                // default; read that bucket first and fall back to the others.
                // Iterating an SdfListProxy is a read — never assign through it
                // (SdfListProxy::operator= would edit the layer).
                const auto first = [](const auto& list_proxy, auto& out) -> bool {
                    for (const auto& item: list_proxy.GetPrependedItems())
                    {
                        out = item;
                        return true;
                    }
                    for (const auto& item: list_proxy.GetAppendedItems())
                    {
                        out = item;
                        return true;
                    }
                    for (const auto& item: list_proxy.GetExplicitItems())
                    {
                        out = item;
                        return true;
                    }
                    return false;
                };

                pxr::SdfReference ref0;
                pxr::SdfPayload pay0;
                const bool has_ref = first(spec->GetReferenceList(), ref0);
                const bool has_pay = !has_ref && first(spec->GetPayloadList(), pay0);
                if (!has_ref && !has_pay) continue; // nothing to replay

                type = idtxcore::PRIM_TYPE_REF;
                created.has_ref = true;

                std::string authored_asset;
                pxr::SdfPath ref_prim;
                if (has_ref)
                {
                    created.ref_type = idtxcore::PRIM_REF_REFERENCE;
                    authored_asset = ref0.GetAssetPath();
                    ref_prim = ref0.GetPrimPath();
                }
                else
                {
                    created.ref_type = idtxcore::PRIM_REF_PAYLOAD;
                    authored_asset = pay0.GetAssetPath();
                    ref_prim = pay0.GetPrimPath();
                }

                const std::string broadcast_asset = ReferencePathResolver::AuthoredToBroadcast(
                    authored_asset, std::filesystem::path(session.stage->GetRootLayer()->GetRealPath()).parent_path());
                created.reference_path = ReferencePathResolver::JoinAssetAndPrim(broadcast_asset, ref_prim);
            }

            create_frames.emplace_back(
                p.GetPathElementCount(),
                SerializeCreatePrimBroadcast(session, p.GetParentPath().GetString(), type, created, seq));
        }
        std::stable_sort(create_frames.begin(), create_frames.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& cf: create_frames)
            frames.push_back(std::move(cf.second));

        // Schema assignments precede attribute frames, so clients already
        // have the correct prim definition when they author those values.
        // Read the exact session-layer list op, including deleted/ordered and
        // explicit-empty opinions, even for prims below a soft-deleted parent.
        for (const auto& p : prim_paths)
        {
            const auto spec = session_layer->GetPrimAtPath(p);
            if (!spec || !spec->HasInfo(pxr::UsdTokens->apiSchemas)) continue;
            std::vector<idtxcore::ApiSchemaListOperation> operations;
            if (!ApiSchemaDispatcher::ReadAuthoredApiSchemas(spec, operations))
            {
                snapshot_failed = true;
                break;
            }
            auto payload = SerializeSetPrimApiSchemasBroadcast(
                session, p.GetString(), operations, seq, /*replace=*/true);
            if (payload.empty())
            {
                snapshot_failed = true;
                break;
            }
            frames.push_back(std::move(payload));
        }

        // Transform frames for every session-layer prim that authored xform
        // ops, read straight from the layer (see
        // TransformDispatcher::ReadAuthoredLocalTransform). A prim with no
        // authored ops (e.g. a bare ancestor `over`, or a just-created prim at
        // the origin) emits none; the client already holds its base transform.
        // By now all created prims have been announced.
        for (const auto& p: prim_paths)
        {
            const pxr::SdfPrimSpecHandle spec = session_layer->GetPrimAtPath(p);
            if (!spec) continue;

            idtxcore::SeparateTransform sep;
            idtxcore::Matrix4dTransform mat;
            bool use_matrix = false;
            if (!TransformDispatcher::ReadAuthoredLocalTransform(spec, sep, mat, use_matrix)) continue;

            idtxcore::BaseMessage msg =
                AssembleXformBroadcast(session, p.GetString(), std::move(sep), std::move(mat), use_matrix);
            msg.set_server_seq(seq);
            std::string payload;
            if (msg.SerializeToString(&payload)) frames.push_back(std::move(payload));
        }

        // Attribute frames: for every session-layer prim, replay its authored
        // arbitrary attribute defaults. Read straight from the Sdf
        // specs via the same codec as live authoring. Transform ops are owned by
        // the transform pass above and skipped here; a spec with no authored
        // default (metadata/connection-only) is skipped. A present default that
        // cannot be encoded aborts the whole snapshot: omitting it then sending
        // SnapshotComplete would wrongly claim a complete snapshot.
        const AttributeAssetContext assets = BuildAssetContext(session, m_locator_.GetRoot());
        for (const auto& p : prim_paths)
        {
            if (snapshot_failed) break;
            const pxr::SdfPrimSpecHandle spec = session_layer->GetPrimAtPath(p);
            if (!spec) continue;

            std::vector<idtxcore::PrimAttribute> attrs;
            for (const pxr::SdfAttributeSpecHandle& attr : spec->GetAttributes())
            {
                if (!attr) continue;
                const std::string name = attr->GetName();
                if (name == "xformOpOrder" || name.rfind("xformOp:", 0) == 0) continue;
                if (!attr->HasDefaultValue()) continue; // metadata/connection-only spec

                idtxcore::PrimAttribute pa;
                if (!AttributeDispatcher::ReadAuthoredAttribute(attr, assets, pa))
                {
                    IDTX_LOG(IDTX_ERROR,
                             "Session {}: cannot encode authored default '{}' on '{}' for snapshot; "
                             "aborting snapshot.", session.id, name, p.GetString());
                    snapshot_failed = true;
                    break;
                }
                attrs.push_back(std::move(pa));
            }
            if (!attrs.empty())
                frames.push_back(
                    SerializeSetPrimAttributesBroadcast(session, p.GetString(), attrs, seq));
        }

        // Active frames last: every path now exists on the client (from REST +
        // the create frames above), so authoring active=false prunes each
        // subtree on the client exactly as it is pruned on the server.
        for (const auto& [path, active]: active_paths)
            frames.push_back(SerializeSetPrimActiveBroadcast(session, path, active, seq));
    }

    // Counted here: the terminal marker below may fail to serialize.
    const std::size_t prim_frames = frames.size();

    // Terminal marker: the client now has the full server state as of seq.
    idtxcore::BaseMessage done;
    done.set_session_id(session.id);
    done.set_server_seq(seq);
    done.set_request_id(command.request_id); // 0 after a join
    auto* boundary = done.mutable_snapshot_complete();
    if (session.collaboration)
    {
        done.set_epoch(session.epoch);
        boundary->set_epoch(session.epoch);
        std::lock_guard lock(session.persistence_mutex);
        boundary->set_base_revision(session.content_revision);
        boundary->set_durable_seq(session.durable_seq.load());
    }
    std::string done_payload;
    if (done.SerializeToString(&done_payload)) frames.push_back(std::move(done_payload));

    {
        std::shared_lock lk(session.clients_mutex);
        auto it = session.clients.find(command.connection);
        if (it == session.clients.end()) return; // left before the snapshot ran

        // A snapshot that could not encode authored state must not claim
        // completeness: close the connection instead of sending a partial
        // snapshot + SnapshotComplete. The client rebuilds on reconnect.
        if (snapshot_failed)
        {
            it->second->close("snapshot_encode_failed");
            IDTX_LOG(IDTX_WARN,
                     "Closed a client of session {}: snapshot could not encode authored state.",
                     session.id);
            return;
        }

        if (session.collaboration && !session.collaboration->Authorize(command.connection, "read")) return;
        for (const auto& f: frames)
            it->second->send_binary(CorrelatedPayload(session, f, 0, command.request_id, false));
        session.versions.RecordSent(command.connection, seq);
    }

    IDTX_LOG(IDTX_INFO, "Sent {} snapshot ({} prim frame(s)) to a client of session {}.",
             command.request_id != 0 ? "requested" : "join", prim_frames, session.id);
}

void SessionManager::HandleCommand(Session& session, CommitCommand& command)
{
    // The file is written here, in order with the session's commands. Its
    // layer is reloaded on the layer thread, because the reload pauses every
    // session using the layer, this one included, which a worker must never
    // wait for. The result is reported once the reload is done, so a caller
    // that sees success, and a session created afterwards, see the committed
    // content. The commit slot stays taken until then.
    CommitResult result = CommitOverrides(session, command.expected_revision);
    if (result.status != CommitStatus::Ok)
    {
        command.result.set_value(std::move(result));
        return;
    }
    IDTX_LOG(IDTX_INFO, "Committed session {} to '{}'.", session.id, session.usd_file);

    const pxr::SdfLayerRefPtr root_layer = session.stage->GetRootLayer();
    auto pending = std::make_shared<CommitCommand>(std::move(command));
    auto reported = std::make_shared<CommitResult>(std::move(result));

    const bool posted = PostLayerJob([this, root_layer, label = session.usd_file, pending, reported] {
        ReloadLayerPausingUsers(root_layer, label);
        // Generators use the shared USD layer registry. Queue only after the
        // reload so the preview cannot render the pre-commit root layer.
        if (m_thumbnails_) m_thumbnails_->SubmitForStage(m_locator_, label);
        pending->result.set_value(std::move(*reported));
    });
    if (!posted)
    {
        IDTX_LOG(IDTX_WARN, "Commit of session {}: shutting down, '{}' was written but not reloaded.", session.id,
                 session.usd_file);
        pending->result.set_value(std::move(*reported));
    }
}

void SessionManager::HandleCommand(Session& session, FlushCommand& command)
{
    if (session.persistence_policy == "persistent_workspace" || command.result)
    {
        CommitResult result;
        try
        {
            result.status = Checkpoint(session, result.error) ? CommitStatus::Ok : CommitStatus::WriteFailed;
            result.durable_seq = session.durable_seq.load();
            std::lock_guard lock(session.persistence_mutex);
            result.source_revision = session.base_revision;
        }
        catch (const std::exception& e)
        {
            result.error = e.what();
        }
        if (result.status != CommitStatus::Ok) session.dirty.store(true);
        if (command.result) command.result->set_value(result);
        // The next interval also records the terminal operation evidence.
        if (command.result) session.dirty.store(true);
        return;
    }
    if (!session.stage) return;
    // Clear the flag before saving so an update applied after this flush is
    // picked up by the next one.
    if (!session.dirty.exchange(false, std::memory_order_relaxed)) return;

    try
    {
        auto sl = session.stage->GetSessionLayer();
        if (sl && !sl->Save())
        {
            IDTX_LOG(IDTX_WARN, "Flush: SdfLayer::Save() reported failure for session {} ('{}').", session.id,
                     session.sidecar_path.string());
            session.dirty.store(true, std::memory_order_relaxed); // retry next tick
        }
    }
    catch (const std::exception& e)
    {
        IDTX_LOG(IDTX_ERROR, "Flush threw for session {}: {}", session.id, e.what());
        session.dirty.store(true, std::memory_order_relaxed);
    }
}

void SessionManager::HandleCommand(Session& session, CorrectionCommand& command)
{
    if (!command.request) return;
    // Clear the mark before reading the state, so an update rejected from now
    // on queues a correction of its own.
    command.request->queued.store(false);
    SendCorrection(session, command.connection, command.request->prim_path);
}

CommitResult SessionManager::CommitOverrides(Session& session, const std::string& expected_revision)
{
    CommitResult result;
    if (!session.stage)
    {
        result.status = CommitStatus::UnknownSession;
        result.error = "unknown session";
        return result;
    }

    const pxr::SdfLayerHandle session_layer = session.stage->GetSessionLayer();
    if (!session_layer || session_layer->IsEmpty())
    {
        result.status = CommitStatus::NothingToCommit;
        result.error = "no authored overrides to commit";
        return result;
    }

    if (session.collaboration || session.persistence_policy == "persistent_workspace" || !expected_revision.empty())
    {
        std::string base;
        {
            std::lock_guard lock(session.persistence_mutex);
            base = session.base_revision;
        }
        try
        {
            if ((!expected_revision.empty() && expected_revision != base) ||
                SessionPersistence::SourceRevision(session.usd_file_absolute) != base)
            {
                result.status = CommitStatus::SourceConflict;
                result.error = "source version differs from the session base revision";
                return result;
            }
        }
        catch (const std::exception& e)
        {
            result.error = e.what();
            return result;
        }
    }
    if (session.persistence_policy == "persistent_workspace" && !Checkpoint(session, result.error)) return result;

    // Best-effort persist of the sidecar so its on-disk state matches what
    // we are about to fold into the original file.
    session_layer->Save();
    if (!StageCommitter::Commit(session.stage, session.usd_file_absolute.string(),
                                std::filesystem::path(m_locator_.GetRoot()), result.error))
    {
        result.status = CommitStatus::WriteFailed;
        return result;
    }

    session.dirty.store(false, std::memory_order_relaxed);
    try
    {
        result.source_revision = SessionPersistence::SourceRevision(session.usd_file_absolute);
        {
            std::lock_guard lock(session.persistence_mutex);
            session.base_revision = result.source_revision;
        }
        if (session.persistence_policy == "persistent_workspace")
        {
            // If this checkpoint fails, retain the pre-publish checkpoint. Its
            // old revision forces explicit conflict recovery after restart.
            std::string checkpoint_error;
            if (!Checkpoint(session, checkpoint_error))
            {
                session.dirty.store(true);
                IDTX_LOG(IDTX_ERROR, "Source published but checkpoint failed: {}", checkpoint_error);
            }
        }
    }
    catch (const std::exception& e)
    {
        IDTX_LOG(IDTX_ERROR, "Published source revision unavailable: {}", e.what());
    }
    result.durable_seq = session.durable_seq.load();
    session.dirty.store(true); // retain final operation status in the next checkpoint
    result.status = CommitStatus::Ok;
    return result;
}

bool SessionManager::SendToConnection(const Session& session, ConnectionId connection_id, const std::string& payload)
{
    if (connection_id == 0 || payload.empty()) return false;
    std::shared_lock lk(session.clients_mutex);
    auto it = session.clients.find(connection_id);
    if (it == session.clients.end()) return false;
    if (session.collaboration && !session.collaboration->Authorize(connection_id, "read")) return false;
    it->second->send_binary(payload);
    return true;
}

void SessionManager::SendAck(Session& session, ConnectionId connection_id, std::uint64_t request_id, bool ok,
                             const char* error)
{
    const std::uint64_t seq = session.server_seq.load();
    if (SendToConnection(
            session, connection_id,
            CorrelatedPayload(session, SerializeAck(session, request_id, seq, ok, error), connection_id, request_id)))
    {
        session.versions.RecordSent(connection_id, seq);
    }
}

void SessionManager::SendSetPrimAttributesAck(Session& session,
                                              ConnectionId connection_id,
                                              std::uint64_t request_id,
                                              const std::string& prim_path,
                                              std::uint64_t seq,
                                              const std::vector<idtxcore::AttributeError>& failed)
{
    if (SendToConnection(
            session, connection_id,
            CorrelatedPayload(session,
                SerializeSetPrimAttributesAck(session, request_id, seq, prim_path, failed),
                connection_id, request_id)))
    {
        session.versions.RecordSent(connection_id, seq);
    }
}

void SessionManager::SendSetPrimApiSchemasAck(
    Session& session, ConnectionId connection_id, std::uint64_t request_id,
    const std::string& prim_path, std::uint64_t seq,
    const std::vector<idtxcore::ApiSchemaError>& failed)
{
    idtxcore::BaseMessage msg;
    msg.set_session_id(session.id);
    msg.set_request_id(request_id);
    msg.set_server_seq(seq);
    auto* ack = msg.mutable_set_prim_api_schemas_ack();
    ack->set_prim_path(prim_path);
    for (const auto& error : failed) *ack->add_failed() = error;
    std::string payload;
    if (msg.SerializeToString(&payload) &&
        SendToConnection(session, connection_id, CorrelatedPayload(session, payload, connection_id, request_id)))
        session.versions.RecordSent(connection_id, seq);
}

void SessionManager::SendCorrection(Session& session,
                                    ConnectionId connection_id,
                                    const std::string& prim_path)
{
    if (!session.stage || connection_id == 0) return;

    // A prim that was soft-deleted after the straggler's update was created is
    // still readable (inactive) via GetPrimAtPath, so a transform correction
    // would wrongly re-place it. Tell the straggler to deactivate instead, with
    // the same message the deletion used, so it converges on the delete.
    if (pxr::SdfPath::IsValidPathString(prim_path))
    {
        const pxr::UsdPrim prim = session.stage->GetPrimAtPath(pxr::SdfPath(prim_path));
        if (prim && !prim.IsActive())
        {
            std::shared_lock lk(session.clients_mutex);
            auto it = session.clients.find(connection_id);
            if (it == session.clients.end()) return;

            const std::uint64_t seq = session.server_seq.fetch_add(1) + 1;
            const std::string payload = SerializeSetPrimActiveBroadcast(session, prim_path, /*active=*/false, seq);
            it->second->send_binary(payload);
            session.versions.RecordCorrection(connection_id, prim_path, seq);
            return;
        }
    }

    std::optional<idtxcore::BaseMessage> msg = BuildBroadcastMessage(session, prim_path);
    if (!msg) return; // unknown prim or no readable transform: nothing to correct

    std::shared_lock lk(session.clients_mutex);
    auto it = session.clients.find(connection_id);
    if (it == session.clients.end()) return;

    // Updates the client sent before it receives this version are stale, so
    // the correction is the last state it gets for the prim.
    const std::uint64_t seq = session.server_seq.fetch_add(1) + 1;
    msg->set_server_seq(seq);
    std::string payload;
    if (!msg->SerializeToString(&payload)) return;
    it->second->send_binary(payload);
    session.versions.RecordCorrection(connection_id, prim_path, seq);
}

// ---------------------------------------------------------------------------
// Broadcast
// ---------------------------------------------------------------------------

void SessionManager::BroadcastResolvedTransform(Session& session, const std::string& prim_path, ConnectionId origin,
                                                std::uint64_t server_seq)
{
    if (!session.stage) return;

    std::string payload;
    if (!BuildBroadcastPayload(session, prim_path, server_seq, payload))
    {
        IDTX_LOG(IDTX_DEBUG, "Skip broadcast: cannot read transform on '{}'.", prim_path);
        return;
    }

    // send_binary only queues the frame on the connection's io thread, so it
    // is cheap to call under the shared lock, and holding the lock keeps a
    // concurrently closing connection registered until the call returns.
    const auto correlated = CorrelatedPayload(session, payload, origin, CurrentAuthoringContext().request_id);
    std::shared_lock lk(session.clients_mutex);
    for (const auto& [id, conn]: session.clients)
    {
        if (id == origin && !session.collaboration) continue;
        if (session.collaboration && !session.collaboration->Authorize(id, "read")) continue;
        conn->send_binary(correlated);
        session.versions.RecordSent(id, server_seq);
    }
}

void SessionManager::BroadcastToAll(Session& session, const std::string& payload, std::uint64_t server_seq)
{
    if (payload.empty()) return;

    const auto& context = CurrentAuthoringContext();
    const auto correlated = CorrelatedPayload(session, payload, context.origin, context.request_id);
    std::shared_lock lk(session.clients_mutex);
    for (const auto& [id, conn]: session.clients)
    {
        if (session.collaboration && !session.collaboration->Authorize(id, "read")) continue;
        conn->send_binary(correlated);
        session.versions.RecordSent(id, server_seq);
    }
}

SessionManager::CommitStatus SessionManager::SubmitCommitSessionCommand(const std::string& session_id,
                                                                        std::string& out_error,
                                                                        const std::string& expected_revision,
                                                                        std::string* operation_id,
                                                                        const std::string& idempotency_key)
{
    // The stage is not checked here: a teardown may be releasing it. The
    // command reports a session without a stage as unknown.
    auto session = Get(session_id);
    if (!session)
    {
        out_error = "unknown session";
        return CommitStatus::UnknownSession;
    }

    if (idempotency_key.size() > 256)
    {
        out_error = "idempotency key exceeds 256 bytes";
        return CommitStatus::InvalidRequest;
    }
    std::shared_future<CommitResult> future;
    auto find_existing = [&]() -> CommitStatus {
        for (const auto& existing: session->operations)
        {
            const bool matching_key = !idempotency_key.empty() && existing.idempotency_key == idempotency_key;
            const bool pending = existing.kind == "publish" &&
                                 existing.result.wait_for(std::chrono::seconds{0}) != std::future_status::ready;
            if (!matching_key && !pending) continue;
            if (existing.kind != "publish" || existing.expected_revision != expected_revision ||
                (pending && !matching_key && !idempotency_key.empty()))
            {
                out_error =
                    matching_key ? "idempotency key reused for a different operation" : "publish already pending";
                return matching_key ? CommitStatus::InvalidRequest : CommitStatus::Unavailable;
            }
            future = existing.result;
            if (operation_id) *operation_id = existing.id;
            break;
        }
        return CommitStatus::Ok;
    };
    {
        std::lock_guard lock(session->persistence_mutex);
        const auto status = find_existing();
        if (status != CommitStatus::Ok) return status;
    }
    if (!future.valid())
    {
        // Acquire outside the receipt lock: completing a checkpoint also takes
        // that lock, and must never wait on a queued publication's caller.
        if (!m_commit_slot_.try_acquire_for(kCommitTimeout))
        {
            out_error = "another commit or upload is still writing";
            return CommitStatus::Unavailable;
        }
        CommitCommand command;
        command.commit_slot = FileWriteSlot(m_commit_slot_);
        command.expected_revision = expected_revision;
        std::lock_guard lock(session->persistence_mutex);
        const auto existing_status = find_existing();
        if (existing_status != CommitStatus::Ok) return existing_status;
        if (!future.valid())
        {
            while (session->operations.size() >= 128 &&
                   session->operations.front().result.wait_for(std::chrono::seconds{0}) == std::future_status::ready)
                session->operations.pop_front();
            if (session->operations.size() >= 128)
            {
                out_error = "operation retention capacity reached";
                return CommitStatus::Unavailable;
            }
            future = command.result.get_future().share();
            const std::string id = idtx::utils::GenerateUuidV4();
            const auto status = Submit(*session, std::move(command));
            if (status != SubmitStatus::Accepted)
            {
                out_error = "session command queue unavailable";
                return CommitStatus::Unavailable;
            }
            session->operations.push_back({id, "publish", idempotency_key, expected_revision, future});
            if (operation_id) *operation_id = id;
        }
    }

    if (future.wait_for(kCommitTimeout) != std::future_status::ready)
    {
        // The commit stays queued and still runs; only the caller stops
        // waiting. Reporting a failure here would invite a retry of a commit
        // that is going to happen anyway.
        out_error = "commit is still in progress";
        IDTX_LOG(IDTX_WARN, "Commit of session {} still running after {}s; reported as pending.", session_id,
                 static_cast<long long>(kCommitTimeout.count()));
        return CommitStatus::Pending;
    }

    try
    {
        CommitResult result = future.get();
        out_error = std::move(result.error);
        return result.status;
    }
    catch (const std::future_error&)
    {
        // The handler failed before producing a result; it logged the cause.
        out_error = "commit failed";
        return CommitStatus::WriteFailed;
    }
}

// ---------------------------------------------------------------------------
// JSON serialization helper for REST responses
// ---------------------------------------------------------------------------

nlohmann::json SessionManager::ToJson(const Session& session)
{
    std::size_t client_count = 0;
    {
        std::shared_lock lk(session.clients_mutex);
        client_count = session.clients.size();
    }
    auto created_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(session.created_at.time_since_epoch()).count();
    // Reuse the DTO's JSON serialization for SessionMode so the field name
    // and string values stay in one place (single_edit / collaborative_edit
    // / ...).
    nlohmann::json mode_j = session.mode;
    std::lock_guard persistence_lock(session.persistence_mutex);
    return nlohmann::json{{"session_id", session.id},
                          {"usd_file", session.usd_file},
                          {"mode", mode_j},
                          {"client_count", client_count},
                          {"created_at", created_ms},
                          {"ws_url", std::string("/ws?sid=") + session.id},
                          {"protocol", "protobuf-binary"},
                          {"persistence_policy", session.persistence_policy},
                          {"idle_timeout_seconds", session.idle_timeout_seconds},
                          {"ttl_seconds", session.ttl_seconds},
                          {"expires_at", session.ttl_seconds > 0 ? created_ms + session.ttl_seconds * 1000 : 0},
                          {"auto_commit", session.auto_commit},
                          {"epoch", session.epoch},
                          {"base_revision", session.base_revision},
                          {"content_revision", session.content_revision},
                          {"server_seq", session.server_seq.load()},
                          {"durable_seq", session.durable_seq.load()},
                          {"acknowledgement", "applied"},
                          {"operation_retention_count", 128}};
}

// ---------------------------------------------------------------------------
// Idle-session reaper
// ---------------------------------------------------------------------------

std::size_t SessionManager::ReapIdleSessions()
{
    const auto now = std::chrono::steady_clock::now();
    const auto wall_now = std::chrono::system_clock::now();

    // Collect the reaped sessions so their teardown (and the drop of the last
    // shared_ptr) happens *after* we release m_mutex_, keeping the map lock
    // hold short and away from USD teardown work.
    std::vector<std::shared_ptr<Session>> reaped;
    {
        std::unique_lock lk(m_mutex_);
        for (auto it = m_sessions_.begin(); it != m_sessions_.end();)
        {
            const auto& session = it->second;
            bool idle = false;
            if (session)
            {
                // Holding m_mutex_ exclusively means no AttachClient/DetachClient
                // can pass Get() (which needs a shared lock on m_mutex_), so the
                // emptiness reading below is stable through the erase (no
                // check-then-act race with a client reconnecting).
                std::shared_lock clk(session->clients_mutex);
                idle = session->persistence_policy != "persistent_workspace" &&
                       ((session->ttl_seconds > 0 &&
                         wall_now - session->created_at >= std::chrono::seconds(session->ttl_seconds)) ||
                        (session->idle_timeout_seconds > 0 && session->clients.empty() && session->empty_since &&
                         now - *session->empty_since >= std::chrono::seconds(session->idle_timeout_seconds)));
            }

            if (idle)
            {
                IDTX_LOG(IDTX_INFO, "Reaping idle session {} (no clients for >= {}s).", it->first,
                         static_cast<long long>(m_idle_timeout_.count()));
                reaped.push_back(session);
                m_closing_.push_back(session);
                it = m_sessions_.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    for (const auto& session: reaped)
    {
        TeardownSession(session);
    }
    return reaped.size();
}

std::size_t SessionManager::SubmitFlushDirtySessionsCommand()
{
    const auto sessions = List();
    std::size_t submitted = 0;
    for (const auto& session: sessions)
    {
        // Only queue work when there is something to save. The consumer
        // re-checks and clears the flag.
        if (!session || !session->dirty.load(std::memory_order_relaxed)) continue;
        if (Submit(*session, FlushCommand{}) == SubmitStatus::Accepted) ++submitted;
    }
    return submitted;
}

void SessionManager::ReaperRun()
{
    // Sweep often enough that shutdown is prompt and the effective deletion
    // delay stays close to the configured timeout, but never busy-loop.
    const auto interval = std::min<std::chrono::seconds>(m_idle_timeout_, std::chrono::seconds{30});
    const auto sweep = std::max<std::chrono::seconds>(interval, std::chrono::seconds{1});

    std::unique_lock<std::mutex> lk(m_reaper_mutex_);
    while (!m_reaper_stop_)
    {
        m_reaper_cv_.wait_for(lk, sweep, [this] { return m_reaper_stop_.load(); });
        if (m_reaper_stop_) break;

        // Run the sweep without holding m_reaper_mutex_ so a concurrent
        // shutdown can still signal us promptly.
        lk.unlock();
        try
        {
            ReapIdleSessions();
        }
        catch (const std::exception& e)
        {
            IDTX_LOG(IDTX_ERROR, "Idle-session reaper sweep threw: {}", e.what());
        }
        catch (...)
        {
            IDTX_LOG(IDTX_ERROR, "Idle-session reaper sweep threw unknown exception.");
        }
        lk.lock();
    }
}

} // namespace session
} // namespace idtx
