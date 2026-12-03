#include "StageNoticeListener.h"

#include <set>
#include <string>
#include <vector>

#include <pxr/usd/sdf/attributeSpec.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/sdf/primSpec.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/stage.h>

#include "AuthoringContext.h"
#include "Session.h"
#include "SessionManager.h"

namespace idtx
{
namespace session
{

namespace
{

// Heuristic to identify a property change that affects a prim's local
// transform. Covers both UsdGeomXformCommonAPI ops and arbitrary xformOps,
// as well as the xformOpOrder attribute itself.
bool IsXformAttribute(const pxr::SdfPath& path)
{
    if (!path.IsPropertyPath()) return false;
    const std::string name = path.GetName();
    if (name == "xformOpOrder") return true;
    return name.rfind("xformOp:", 0) == 0;
}

// Return true when @p prim_spec (which lives on the session layer) authors
// any transform-related attribute opinion for the prim, so the client
// already sees a value that wins by composition strength over anything the
// root layer might supply after a reload.
//
// Transform-related means either the ordering attribute (`xformOpOrder`) or
// any concrete op (`xformOp:*`). This mirrors IsXformAttribute() above so
// the "reload" branch stays consistent with the "authored on stage" branch.
bool SessionLayerHasXformOverride(const pxr::SdfPrimSpecHandle& prim_spec)
{
    if (!prim_spec) return false;
    for (const auto& attr_spec : prim_spec->GetAttributes())
    {
        if (!attr_spec) continue;
        const std::string name = attr_spec->GetName();
        if (name == "xformOpOrder") return true;
        if (name.rfind("xformOp:", 0) == 0) return true;
    }
    return false;
}

} // namespace

StageNoticeListener::StageNoticeListener(SessionManager* manager,
                                         std::weak_ptr<Session> session)
    : m_manager_(manager)
    , m_session_(std::move(session))
{}

StageNoticeListener::~StageNoticeListener()
{
    Revoke();
}

void StageNoticeListener::Register()
{
    if (m_registered_) return;
    auto session = m_session_.lock();
    if (!session || !session->stage)
    {
        IDTX_LOG(IDTX_WARN, "StageNoticeListener::Register called without a valid session/stage.");
        return;
    }

    // Register against the specific stage so other sessions' notices don't
    // reach this listener.
    m_key_ = pxr::TfNotice::Register(
        pxr::TfWeakPtr<StageNoticeListener>(this),
        &StageNoticeListener::OnObjectsChanged,
        session->stage);
    m_registered_ = true;
    IDTX_LOG(IDTX_DEBUG, "TfNotice listener registered for session {}.", session->id);
}

void StageNoticeListener::Revoke()
{
    if (!m_registered_) return;
    pxr::TfNotice::Revoke(m_key_);
    m_registered_ = false;
}

void StageNoticeListener::OnObjectsChanged(const pxr::UsdNotice::ObjectsChanged& notice,
                                           const pxr::UsdStageWeakPtr& /*sender*/)
{
    auto session = m_session_.lock();
    if (!session || !m_manager_) return;

    // Describes the operation on this (the sending) thread, which for a
    // reload of a shared layer is the layer thread, not this session's
    // consumer.
    const AuthoringContext& context = CurrentAuthoringContext();
    const bool own_command = context.session == session.get();

    // Only this session's consumer may change its stage, and only a reload
    // that paused this session may change a layer it shares. Anything else
    // means a missing pause or an out-of-date Session::used_layers.
    if (context.reload ? !context.IsPaused(session.get()) : !own_command)
    {
        IDTX_LOG(IDTX_ERROR,
                 "Stage notice for session {} from a thread that does not own its stage{}.",
                 session->id,
                 context.reload ? " (reload without pausing it; used_layers out of date?)" : "");
    }
    const ConnectionId origin = own_command ? context.origin : 0;

    // Prim creation announces itself with a CreatePrimBroadcast (sent to every
    // client, including the originator). The authoring still fires a resync
    // notice for the new prim; dropping it here keeps the generic transform
    // path from broadcasting the same creation a second time and bumping
    // server_seq out from under the explicit broadcast.
    if (own_command && context.creating)
    {
        IDTX_LOG(IDTX_DEBUG,
                 "Ignoring stage notice in session {}: prim creation broadcasts explicitly.",
                 session->id);
        return;
    }

    // Soft delete / undo-delete announces itself with a SetPrimActiveBroadcast.
    // The SetActive() authoring still fires a resync for the (de)activated prim.
    // Dropping it here is essential, not just an optimization: an inactive prim
    // is still readable via GetPrimAtPath, so the generic transform path below
    // would read it and broadcast a stale transform frame in place of the
    // delete signal, and would bump server_seq out from under the explicit
    // broadcast.
    if (own_command && context.setting_active)
    {
        IDTX_LOG(IDTX_DEBUG,
                 "Ignoring stage notice in session {}: prim active-state broadcasts explicitly.",
                 session->id);
        return;
    }

    // An arbitrary-attribute batch announces itself with a
    // SetPrimAttributesBroadcast (sent to every client, including the
    // originator). Creating a new SdfAttributeSpec can fire a resync of the
    // prim path; dropping it here keeps the generic transform path from
    // spuriously bumping server_seq, and - on a prim that already authors
    // xformOps - from re-broadcasting a transform frame out from under the
    // explicit attribute broadcast. Same defense-in-depth as creating /
    // setting_active above.
    if (own_command && context.setting_attributes)
    {
        IDTX_LOG(IDTX_DEBUG,
                 "Ignoring stage notice in session {}: attributes broadcast explicitly.",
                 session->id);
        return;
    }

    if (own_command && context.setting_api_schemas)
    {
        IDTX_LOG(IDTX_DEBUG,
                 "Ignoring stage notice in session {}: API schemas broadcast explicitly.",
                 session->id);
        return;
    }

    // -----------------------------------------------------------------
    // Reload branch
    //
    // A layer this stage uses was reloaded with SdfLayer::Reload(force=true)
    // on the layer thread (SessionManager::ReloadLayerPausingUsers), possibly
    // for another session's commit or for a file this stage only references.
    // Nothing is sent per prim: the reload is announced with LayerReloaded
    // afterwards, upon which clients re-fetch the file and request a
    // snapshot. The branch only advances the session's version and records
    // which prims changed, so client updates made before the reload count
    // as stale.
    //
    // In the notice the affected paths reflect *authored* changes on the
    // reloaded layer, but the resolved value on the composed stage may still
    // be masked by an opinion on the session layer (where every client-driven
    // edit lives). Such a prim did not change for the session, so it is not
    // recorded.
    // -----------------------------------------------------------------
    if (context.reload)
    {
        const pxr::SdfLayerHandle session_layer =
            session->stage ? session->stage->GetSessionLayer() : pxr::SdfLayerHandle();

        std::set<std::string> reload_prims;
        for (const pxr::SdfPath& p : notice.GetResyncedPaths())
        {
            if (p.IsPrimPath())              reload_prims.insert(p.GetString());
            else if (p.IsPropertyPath())     reload_prims.insert(p.GetPrimPath().GetString());
        }
        for (const pxr::SdfPath& p : notice.GetChangedInfoOnlyPaths())
        {
            if (p.IsPrimPath())              reload_prims.insert(p.GetString());
            else if (p.IsPropertyPath())     reload_prims.insert(p.GetPrimPath().GetString());
        }

        if (reload_prims.empty())
        {
            IDTX_LOG(IDTX_DEBUG,
                     "Reload notice in session {} carried no affected prim paths.",
                     session->id);
            return;
        }

        IDTX_LOG(IDTX_DEBUG,
                 "Reload notice in session {} affects {} prim(s); filtering against session layer.",
                 session->id, reload_prims.size());

        // One state version for the whole reload. LayerReloaded carries it.
        const std::uint64_t seq = session->server_seq.fetch_add(1) + 1;

        for (const auto& prim_path_str : reload_prims)
        {
            // If the session layer authors a transform override for the
            // prim, its resolved transform did not change - skip.
            if (session_layer && pxr::SdfPath::IsValidPathString(prim_path_str))
            {
                const pxr::SdfPrimSpecHandle prim_spec =
                    session_layer->GetPrimAtPath(pxr::SdfPath(prim_path_str));
                if (SessionLayerHasXformOverride(prim_spec)) continue;
            }
            session->versions.RecordChange(prim_path_str, seq, /*writer=*/0);
        }
        return;
    }

    // Collect the affected prim paths once. xformOp authoring shows up under
    // GetChangedInfoOnlyPaths() (it is a property value/metadata change) but
    // some workflows (re-creating ops from scratch) can also produce resyncs.
    std::set<std::string> affected_prims;

    for (const pxr::SdfPath& p : notice.GetChangedInfoOnlyPaths())
    {
        if (IsXformAttribute(p))
        {
            affected_prims.insert(p.GetPrimPath().GetString());
        }
    }
    for (const pxr::SdfPath& p : notice.GetResyncedPaths())
    {
        if (p.IsPrimPath())
        {
            // We don't know which property changed in a resync; broadcasting
            // the prim's resolved transform is safe and idempotent.
            affected_prims.insert(p.GetString());
        }
        else if (IsXformAttribute(p))
        {
            affected_prims.insert(p.GetPrimPath().GetString());
        }
    }

    if (affected_prims.empty()) return;

    /* TODO: IDTX_DEBUG is not filtered in release builds and the logger directly writes to std::cout in IDTXCoreLogger.h.
     * std::cout will lock for this. Which means that any change notice potentially has to wait on a debug line.
     * This lock is the same for every session and every log because the logger always writes to std::cout.
     * Ultimately, the logger should get a proper implementation that works well in a multi-threaded environment
     * but this is the most hazardous line, thus commenting here for awareness.
     *
     * Note also: While std::cout currently ensures that there are no races on the FILE itself,
     * it does not prevent line interleaving. It locks for every "<<", which means between them another thread could
     * acquire the lock and write its content into the underlying buffer in between.
     */
    /* Disabled for the reasons above.
     *IDTX_LOG(IDTX_DEBUG, "Stage change in session {} affects {} prim(s); broadcasting.",
     *        session->id, affected_prims.size());
     */

    // One state version per notice: all broadcasts of this change share it.
    const std::uint64_t seq = session->server_seq.fetch_add(1) + 1;
    for (const auto& prim_path : affected_prims)
    {
        session->versions.RecordChange(prim_path, seq, origin);
        m_manager_->BroadcastResolvedTransform(*session, prim_path, origin, seq);
    }
}

} // namespace session
} // namespace idtx
