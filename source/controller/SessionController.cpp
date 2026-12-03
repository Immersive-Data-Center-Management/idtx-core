#include "SessionController.h"

#include <algorithm>
#include <exception>
#include <set>
#include <utility>
#include <variant>
#include <nlohmann/json.hpp>
#include "dto/ErrorResponse.h"
#include "dto/JsonDto.h"
#include "dto/SessionDto.h"
#include "session/Session.h"
#include "session/SessionManager.h"
#include "session/StageCatalog.h"
#include "session/RuntimePresence.h"

using json = nlohmann::json;
using idtx::dto::make_error;
using Contract = idtx::session::CollaborationContract;
using Manager = idtx::session::SessionManager;
namespace
{
bool Allowed(const idtx::session::Session& session, const SessionController::Principal& principal,
             const std::string& permission)
{
    return !session.collaboration || (principal.authenticated && principal.expires_at > Contract::Now() &&
                                      session.collaboration->AuthorizePrincipal(principal.sub, permission));
}
json Describe(const idtx::session::Session& session, const SessionController::Principal& principal)
{
    auto result = Manager::ToJson(session);
    if (session.collaboration)
    {
        const auto& contract = *session.collaboration;
        result["profile"] = contract.profile;
        auto features = contract.Features();
        const auto rights = contract.Rights(principal.sub);
        if (!rights.presence_read && !rights.presence_publish) features.erase("runtime_presence_v1");
        result["features"] = features;
        result["visibility"] = contract.visibility;
        result["capacity"] = contract.capacity;
        result["collaboration_root"] = contract.protected_root;
        result["stage_id"] = contract.stage_id;
        result["permissions"] = contract.Rights(principal.sub).ToJson();
        result["join_url"] = "/api/v1/sessions/" + session.id + "/join";
        result["ws_url"] = nullptr; // returned only by an authorized membership admission
    }
    else
        result["profile"] = "legacy";
    return result;
}
crow::response JsonResponse(int status, const json& value)
{
    crow::response result(status, value.dump());
    result.set_header("Content-Type", "application/json");
    return result;
}
} // namespace

SessionController::SessionController(std::shared_ptr<Manager> manager)
    : m_manager_(std::move(manager)),
      m_catalog_(std::make_shared<idtx::session::StageCatalog>(m_manager_->GetLocator()))
{
}

crow::response SessionController::GetSessionList(const crow::request& req, const Principal& principal)
{
    try
    {
        std::optional<idtx::dto::SessionMode> mode;
        if (const auto token = req.url_params.get("mode")) mode = json(token).get<idtx::dto::SessionMode>();
        json sessions = json::array();
        for (const auto& session: m_manager_->List())
            if (Allowed(*session, principal, "read") && (!mode || session->mode == *mode))
                sessions.push_back(Describe(*session, principal));
        return JsonResponse(200, {{"sessions", sessions}});
    }
    catch (const std::exception& e)
    {
        return make_error(400, "invalid_request", e.what());
    }
}

crow::response SessionController::GetSession(const std::string& id, const Principal& principal,
                                             const std::string& expected_mode)
{
    const auto session = m_manager_->Get(id);
    if (!session) return make_error(404, "not_found", "Session not found.");
    if (!Allowed(*session, principal, "read"))
        return make_error(403, "permission_denied", "Session read permission required.");
    if (!expected_mode.empty())
    {
        try
        {
            if (json(expected_mode).get<idtx::dto::SessionMode>() != session->mode)
                return make_error(409, "mode_mismatch", "The stored session mode differs from the requested mode.");
        }
        catch (const std::exception& e)
        {
            return make_error(400, "invalid_request", e.what());
        }
    }
    return JsonResponse(200, Describe(*session, principal));
}

crow::response SessionController::CreateSession(const crow::request& req, const Principal& principal)
{
    try
    {
        auto body = json::parse(req.body);
        if (!body.is_object()) return make_error(400, "invalid_request", "Body must be an object.");
        if (body.contains("stage_id"))
        {
            const auto stage = m_catalog_->Find(body.at("stage_id").get<std::string>());
            if (stage.is_null()) return make_error(404, "stage_not_found", "Stage not found.");
            if (body.contains("usd_file") && body.at("usd_file") != stage.at("usd_file"))
                return make_error(400, "stage_identity_mismatch", "stage_id and usd_file disagree.");
            body["usd_file"] = stage.at("usd_file");
        }
        const auto parsed = body.get<idtx::dto::CreateSessionRequest>();
        if (parsed.usd_file.empty()) return make_error(400, "invalid_request", "usd_file must not be empty.");
        const auto stage = m_catalog_->FindByFile(parsed.usd_file);
        if (!m_catalog_->Allowed(parsed.usd_file, principal.sub, "read"))
            return make_error(403, "permission_denied", "Stage read permission required.");
        if (!stage.is_null() && parsed.profile != "embedded-v1")
            return make_error(409, "incompatible_content_policy",
                              "Managed stages require embedded-v1 membership and content policy.");
        if (parsed.persistence_policy != "ephemeral" && parsed.persistence_policy != "persistent_workspace")
            return make_error(400, "unsupported_persistence_policy", "Unknown persistence policy.");
        if (parsed.profile != "legacy" && parsed.profile != "embedded-v1")
            return make_error(400, "unsupported_profile", "Unknown collaboration profile.");
        std::shared_ptr<Contract> contract;
        if (parsed.profile == "embedded-v1")
        {
            static const std::set<std::string> fields = {"usd_file",
                                                         "stage_id",
                                                         "mode",
                                                         "auto_commit",
                                                         "profile",
                                                         "persistence_policy",
                                                         "collaboration_root",
                                                         "visibility",
                                                         "capacity",
                                                         "max_prim_count",
                                                         "acl",
                                                         "required_features",
                                                         "idle_timeout_seconds",
                                                         "ttl_seconds"};
            for (auto it = body.begin(); it != body.end(); ++it)
                if (!fields.contains(it.key()))
                    return make_error(400, "unsupported_field", "Unsupported embedded session field: " + it.key());
            if (!principal.authenticated || principal.sub.empty() || principal.expires_at <= Contract::Now())
                return make_error(401, "authentication_required", "An authenticated principal is required.");
            if (!body.contains("mode") || (parsed.mode != idtx::dto::SessionMode::CollaborativeEdit &&
                                           parsed.mode != idtx::dto::SessionMode::CollaborativeRuntime))
                return make_error(400, "mode_mismatch", "embedded-v1 requires an explicit collaborative mode.");
            if (stage.is_null())
                return make_error(409, "ineligible_stage", "embedded-v1 requires a managed stage from /api/v1/stages.");
            auto metadata = body;
            metadata["owner"] = stage.at("owner");
            metadata["stage_id"] = stage.at("stage_id");
            if (body.contains("acl") && body.at("acl") != stage.at("acl"))
                return make_error(403, "permission_denied", "Session ACL must preserve the stage ACL.");
            metadata["acl"] = stage.at("acl");
            metadata["protected_root"] = body.value("collaboration_root", "/World");
            contract = Contract::FromMetadata(metadata);
            for (const auto& feature: body.value("required_features", std::set<std::string>{}))
            {
                if (feature == "runtime_presence_v1" && parsed.mode != idtx::dto::SessionMode::CollaborativeRuntime)
                    return make_error(409, "mode_mismatch", "Player presence requires collaborative_runtime.");
                if (!contract->Features().contains(feature))
                    return make_error(409, "unsupported_feature", "Required feature is unavailable: " + feature);
            }
            if (parsed.auto_commit && !contract->AuthorizePrincipal(principal.sub, "manage"))
                return make_error(403, "permission_denied", "Auto commit requires management rights.");
        }
        else if (body.contains("required_features") && !body.at("required_features").empty())
            return make_error(400, "unsupported_feature", "Legacy sessions cannot promise embedded features.");
        json metadata = contract ? contract->Metadata() : json::object();
        if (!stage.is_null()) metadata["stage_id"] = stage.at("stage_id");
        if (body.contains("idle_timeout_seconds")) metadata["idle_timeout_seconds"] = body.at("idle_timeout_seconds");
        if (body.contains("ttl_seconds")) metadata["ttl_seconds"] = body.at("ttl_seconds");
        std::string error;
        Manager::CreateStatus status = Manager::CreateStatus::Ok;
        auto session = m_manager_->Create(parsed.usd_file, parsed.mode, error, status, parsed.auto_commit,
                                          parsed.persistence_policy, metadata);
        if (!session)
        {
            if (status == Manager::CreateStatus::FileNotFound) return make_error(404, "not_found", error);
            if (status == Manager::CreateStatus::StageOpenFailed) return make_error(409, "stage_open_failed", error);
            return make_error(500, "internal_error", error);
        }
        auto result = JsonResponse(201, Describe(*session, principal));
        result.set_header("Location", "/api/v1/sessions/" + session->id);
        return result;
    }
    catch (const std::exception& e)
    {
        return make_error(400, "invalid_request", e.what());
    }
}

crow::response SessionController::DeleteSession(const std::string& id, const Principal& principal)
{
    const auto session = m_manager_->Get(id);
    if (!session) return make_error(404, "not_found", "Session not found.");
    if (!Allowed(*session, principal, "manage"))
        return make_error(403, "permission_denied", "Session management permission required.");
    if (!m_manager_->Destroy(id)) return make_error(404, "not_found", "Session not found.");
    return crow::response(204);
}

crow::response SessionController::CommitSession(const std::string& id, const crow::request& req,
                                                const Principal& principal)
{
    const auto session = m_manager_->Get(id);
    if (!session) return make_error(404, "not_found", "Session not found.");
    if (!Allowed(*session, principal, "manage"))
        return make_error(403, "permission_denied", "Session management permission required.");
    try
    {
        const auto body = req.body.empty() ? json::object() : json::parse(req.body);
        const auto revision = body.value("base_revision", "");
        if (session->collaboration && revision.empty())
            return make_error(428, "base_revision_required", "Publish requires the source base revision.");
        const auto key = body.value("idempotency_key", req.get_header_value("Idempotency-Key"));
        if (session->collaboration && key.empty())
            return make_error(400, "idempotency_key_required", "Publish requires an idempotency key.");
        std::string error, operation;
        const auto status = m_manager_->SubmitCommitSessionCommand(id, error, revision, &operation, key);
        using Status = Manager::CommitStatus;
        const auto failure = [&](int code, const char* reason) {
            json body = {{"error", reason}, {"message", error}};
            if (!operation.empty())
            {
                body["operation_id"] = operation;
                body["status_url"] = "/api/v1/sessions/" + id + "/operations/" + operation;
            }
            return JsonResponse(code, body);
        };
        if (status == Status::Ok || status == Status::Pending)
        {
            auto result = JsonResponse(status == Status::Ok ? 200 : 202,
                                       {{"committed", status == Status::Ok},
                                        {"pending", status == Status::Pending},
                                        {"session_id", id},
                                        {"operation_id", operation},
                                        {"status_url", "/api/v1/sessions/" + id + "/operations/" + operation},
                                        {"reload_required", status == Status::Ok}});
            result.set_header("Location", "/api/v1/sessions/" + id + "/operations/" + operation);
            return result;
        }
        if (status == Status::NothingToCommit) return failure(409, "nothing_to_commit");
        if (status == Status::SourceConflict) return failure(409, "source_version_conflict");
        if (status == Status::InvalidRequest) return failure(400, "invalid_request");
        if (status == Status::UnknownSession) return failure(404, "not_found");
        if (status == Status::Unavailable) return failure(503, "unavailable");
        return failure(500, "commit_failed");
    }
    catch (const std::exception& e)
    {
        return make_error(400, "invalid_request", e.what());
    }
}

crow::response SessionController::GetProtocol(const crow::request& req, const Principal& principal)
{
    json result = {
        {"protocol_version", 1},
        {"wire", "protobuf-binary"},
        {"supported_modes", {"single_edit", "single_runtime", "collaborative_edit", "collaborative_runtime"}},
        {"profiles", {"legacy", "embedded-v1"}},
        {"embedded_modes", {"collaborative_edit", "collaborative_runtime"}},
        {"common_features", Contract::CommonFeatures()},
        {"operations", {"create", "transform", "active", "attributes", "snapshot"}},
        {"creation_initial_values", {{"fields", {"local_transform", "attributes"}}, {"atomic", true}}},
        {"result_correlation", {"request_id", "origin_membership_id", "canonical_origin_echo", "mutation_receipt"}},
        {"typed_values",
         {{"encoding", "PrimAttribute.type_name plus typed lanes and is_array"},
          {"max_absolute_number", 1e12},
          {"finite_numbers_required", true}}},
        {"allowed_properties",
         {"visibility", "purpose", "primvars:displayColor", "primvars:displayOpacity", "size", "radius", "height",
          "width", "length", "axis", "doubleSided", "extent"}},
        {"asset_policy",
         "standalone data-only managed layers; external composition and executable properties rejected"},
        {"root_policy", {{"root", "/World"}, {"protected", true}, {"data_only", true}}},
        {"limits",
         {{"frame_bytes", Contract::MaxFrameBytes},
          {"retained_results", 1024},
          {"retained_result_bytes", 4194304},
          {"capacity", 256},
          {"membership_seconds", Contract::MembershipLifetimeSeconds}}},
        {"persistence_policies", {"ephemeral", "persistent_workspace"}},
        {"acknowledgement", "applied; checkpoint reports durable_seq separately"},
        {"presence",
         {{"feature", "runtime_presence_v1"},
          {"allowed_mode", "collaborative_runtime"},
          {"wire", "json-text"},
          {"transient", true}}}};
    result["presence"]["policy"] = idtx::session::RuntimePresence::Policy("/World");
    if (const auto id = req.url_params.get("session_id"))
    {
        auto session = m_manager_->Get(id);
        if (!session) return make_error(404, "not_found", "Session not found.");
        if (!Allowed(*session, principal, "read"))
            return make_error(403, "permission_denied", "Session read permission required.");
        result["session"] = Describe(*session, principal);
    }
    return JsonResponse(200, result);
}

crow::response SessionController::JoinSession(const std::string& id, const crow::request& req,
                                              const Principal& principal)
{
    const auto session = m_manager_->Get(id);
    if (!session) return make_error(404, "not_found", "Session not found.");
    if (!session->collaboration)
        return make_error(409, "incompatible_content_policy",
                          "This legacy session has no enforced embedded content policy.");
    if (!Allowed(*session, principal, "read"))
        return make_error(403, "permission_denied", "Session read permission required.");
    try
    {
        const auto body = json::parse(req.body);
        if (body.value("profile", "") != "embedded-v1")
            return make_error(409, "unsupported_profile", "embedded-v1 negotiation is required.");
        const auto mode = body.at("mode").get<idtx::dto::SessionMode>();
        const auto features = body.value("required_features", std::set<std::string>{});
        std::string error;
        const auto member = session->collaboration->Join(principal.sub, principal.expires_at, mode, features,
                                                         body.value("role", "observer"), error);
        if (!member)
            return make_error(error == "permission_denied" ? 403 : 409, error, "Membership admission rejected.");
        return JsonResponse(201, {{"session_id", id},
                                  {"mode", session->mode},
                                  {"profile", "embedded-v1"},
                                  {"membership_id", member->id},
                                  {"client_id", member->client_id},
                                  {"principal", member->principal},
                                  {"expires_at", member->expires_at},
                                  {"role", member->role},
                                  {"features", member->features},
                                  {"permissions", member->permissions.ToJson()},
                                  {"ws_url", "/ws?sid=" + id + "&membership_id=" + member->id + "&mode=" +
                                                 json(session->mode).get<std::string>() + "&profile=embedded-v1"},
                                  {"session", Describe(*session, principal)}});
    }
    catch (const std::exception& e)
    {
        return make_error(400, "invalid_request", e.what());
    }
}

crow::response SessionController::RevokeMembership(const std::string& id, const std::string& member_id,
                                                   const Principal& principal)
{
    const auto session = m_manager_->Get(id);
    if (!session) return make_error(404, "not_found", "Session not found.");
    if (!session->collaboration)
        return make_error(409, "unsupported_profile", "Explicit memberships require embedded-v1.");
    if (!Allowed(*session, principal, "manage") &&
        !(Allowed(*session, principal, "read") && session->collaboration->OwnedMembership(member_id, principal.sub)))
        return make_error(403, "permission_denied", "Only the member or a session manager may revoke membership.");
    if (!session->collaboration->Revoke(member_id)) return make_error(404, "not_found", "Membership not found.");
    return crow::response(204);
}

crow::response SessionController::CheckpointSession(const std::string& id, const Principal& principal)
{
    const auto session = m_manager_->Get(id);
    if (!session) return make_error(404, "not_found", "Session not found.");
    if (!Allowed(*session, principal, "manage"))
        return make_error(403, "permission_denied", "Session management permission required.");
    if (session->persistence_policy != "persistent_workspace")
        return make_error(409, "persistence_policy_mismatch",
                          "A durable checkpoint requires persistent_workspace policy.");
    std::string error;
    std::string operation_id;
    const auto status = m_manager_->SubmitCheckpointSessionCommand(id, error, operation_id);
    if (status == Manager::CommitStatus::Ok || status == Manager::CommitStatus::Pending)
        return JsonResponse(status == Manager::CommitStatus::Ok ? 200 : 202,
                            {{"session_id", id},
                             {"durable_seq", session->durable_seq.load()},
                             {"pending", status == Manager::CommitStatus::Pending},
                             {"operation_id", operation_id},
                             {"status_url", "/api/v1/sessions/" + id + "/operations/" + operation_id}});
    return make_error(status == Manager::CommitStatus::Unavailable ? 503 : 500, "checkpoint_failed", error);
}

crow::response SessionController::GetOperation(const std::string& id, const std::string& operation_id,
                                               const Principal& principal)
{
    const auto session = m_manager_->Get(id);
    if (!session) return make_error(404, "not_found", "Session not found.");
    if (!Allowed(*session, principal, "manage"))
        return make_error(403, "permission_denied", "Session management permission required.");
    const auto operation = m_manager_->GetOperationStatus(id, operation_id);
    if (operation.is_null()) return make_error(404, "not_found", "Operation not found.");
    return JsonResponse(200, operation);
}

crow::response SessionController::GetStages(const crow::request& req, const Principal& principal)
{
    try
    {
        std::size_t offset = 0, limit = 50;
        const auto parse = [](const char* value) -> std::size_t {
            const std::string token(value);
            if (token.empty() ||
                !std::all_of(token.begin(), token.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
                throw std::invalid_argument("Invalid pagination value");
            return std::stoull(token);
        };
        if (auto value = req.url_params.get("offset")) offset = parse(value);
        if (auto value = req.url_params.get("limit")) limit = parse(value);
        if (limit == 0 || limit > 200) return make_error(400, "invalid_request", "limit must be between 1 and 200.");
        const auto filter = req.url_params.get("name_contains");
        const auto eligible = req.url_params.get("eligible");
        if (eligible && std::string(eligible) != "true" && std::string(eligible) != "false")
            return make_error(400, "invalid_request", "eligible must be true or false.");
        const auto subject =
            principal.authenticated && principal.expires_at > Contract::Now() ? principal.sub : std::string{};
        return JsonResponse(200, m_catalog_->List(subject, filter ? filter : "", offset, limit,
                                                  eligible && std::string(eligible) == "true"));
    }
    catch (const std::invalid_argument& e)
    {
        return make_error(400, "invalid_request", e.what());
    }
    catch (const std::exception& e)
    {
        return make_error(500, "catalog_unavailable", e.what());
    }
}

crow::response SessionController::GetMutationReceipt(const std::string& id, const std::string& member,
                                                     const std::string& request_id, const Principal& principal)
{
    const auto session = m_manager_->Get(id);
    if (!session) return make_error(404, "not_found", "Session not found.");
    if (!session->collaboration)
        return make_error(409, "unsupported_profile", "Mutation receipts require embedded-v1.");
    if (!Allowed(*session, principal, "read"))
        return make_error(403, "permission_denied", "Session read permission required.");
    try
    {
        if (request_id.empty() ||
            !std::all_of(request_id.begin(), request_id.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
            return make_error(400, "invalid_request", "request_id must be an unsigned integer.");
        const auto receipt = session->operation_evidence.Lookup(principal.sub, member, std::stoull(request_id));
        if (receipt.is_null())
            return make_error(404, "result_not_retained", "No receipt is retained for this principal and request.");
        return JsonResponse(200, receipt);
    }
    catch (const std::exception& e)
    {
        return make_error(400, "invalid_request", e.what());
    }
}

crow::response SessionController::CreateStage(const crow::request& req, const Principal& principal)
{
    if (!principal.authenticated || principal.expires_at <= Contract::Now())
        return make_error(401, "authentication_required", "An authenticated principal is required.");
    try
    {
        const auto body = json::parse(req.body);
        const auto key = body.value("idempotency_key", req.get_header_value("Idempotency-Key"));
        bool replayed = false;
        auto stage = m_catalog_->Create(principal.sub, body, key, replayed);
        stage["replayed"] = replayed;
        return JsonResponse(replayed ? 200 : 201, stage);
    }
    catch (const std::invalid_argument& e)
    {
        const std::string code = e.what();
        return make_error(code == "idempotency_key_conflict" ? 409 : 400, code, "Stage creation rejected.");
    }
    catch (const json::exception& e)
    {
        return make_error(400, "invalid_request", e.what());
    }
    catch (const std::exception& e)
    {
        return make_error(500, "stage_creation_failed", e.what());
    }
}
