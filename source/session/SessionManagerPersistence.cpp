// SPDX-FileCopyrightText: 2026 SAP SE or an SAP affiliate company and idtx-core contributors
// SPDX-License-Identifier: Apache-2.0
#include "SessionManager.h"
#include "SessionPersistence.h"

#include <regex>
#include <pxr/usd/sdf/layer.h>
#include "utils/Uuid.h"

namespace idtx::session
{
namespace
{
const char* ResultCode(CommitStatus status)
{
    switch (status)
    {
        case CommitStatus::Ok: return "completed";
        case CommitStatus::Pending: return "pending";
        case CommitStatus::NothingToCommit: return "nothing_to_commit";
        case CommitStatus::SourceConflict: return "source_version_conflict";
        case CommitStatus::InvalidRequest: return "invalid_request";
        case CommitStatus::UnknownSession: return "unknown_session";
        case CommitStatus::Unavailable: return "unavailable";
        default: return "failed";
    }
}
nlohmann::json ReceiptJson(const Session::OperationReceipt& receipt)
{
    nlohmann::json result{{"operation_id", receipt.id}, {"kind", receipt.kind}, {"status", "pending"}};
    if (receipt.result.wait_for(std::chrono::seconds{0}) == std::future_status::ready)
    {
        try
        {
            const auto& outcome = receipt.result.get();
            result["status"] = ResultCode(outcome.status);
            if (outcome.error == "indeterminate_after_restart") result["status"] = "indeterminate";
            result["error"] = outcome.error;
            result["durable_seq"] = outcome.durable_seq;
            result["source_revision"] = outcome.source_revision;
        }
        catch (const std::future_error&) { result["status"] = "indeterminate"; }
    }
    return result;
}
}

bool SessionManager::Checkpoint(Session& session, std::string& error)
{
    if (!session.stage || !session.stage->GetSessionLayer())
    {
        error = "session has no stage";
        return false;
    }
    if (session.persistence_policy != "persistent_workspace")
    {
        error = "checkpoint requires persistent_workspace policy";
        return false;
    }
    std::string layer;
    if (!session.stage->GetSessionLayer()->ExportToString(&layer))
    {
        error = "cannot serialize session layer";
        return false;
    }
    const auto sequence = session.server_seq.load();
    auto metadata = session.persistence_metadata;
    if (session.collaboration) metadata.update(session.collaboration->Metadata());
    nlohmann::json document;
    {
        std::lock_guard lock(session.persistence_mutex);
        document = {{"format", 1}, {"session_id", session.id}, {"usd_file", session.usd_file},
            {"mode", session.mode}, {"auto_commit", session.auto_commit},
            {"persistence_policy", session.persistence_policy}, {"metadata", metadata},
            {"base_revision", session.base_revision}, {"epoch", session.epoch},
            {"durable_seq", sequence}, {"layer", std::move(layer)},
            {"created_at", std::chrono::duration_cast<std::chrono::milliseconds>(session.created_at.time_since_epoch()).count()}};
        auto receipts = nlohmann::json::array();
        for (const auto& operation : session.operations)
        {
            auto receipt = ReceiptJson(operation);
            receipt["idempotency_key"] = operation.idempotency_key;
            receipt["expected_revision"] = operation.expected_revision;
            receipts.push_back(std::move(receipt));
        }
        document["operations"] = std::move(receipts);
        document["mutation_evidence"] = session.operation_evidence.Snapshot();
    }
    if (!SessionPersistence::WriteCheckpoint(m_sessions_dir_ / (session.id + ".checkpoint.json"), document, error))
        return false;
    session.durable_seq.store(sequence);
    session.dirty.store(false);
    return true;
}

void SessionManager::RestorePersistentSessions()
{
    std::error_code ec;
    std::filesystem::directory_iterator entries(m_sessions_dir_, ec);
    if (ec) return;
    for (const auto& entry : entries)
    {
        if (!entry.is_regular_file() || !entry.path().filename().string().ends_with(".checkpoint.json")) continue;
        try
        {
            const auto saved = SessionPersistence::ReadCheckpoint(entry.path());
            const auto id = saved.at("session_id").get<std::string>();
            static const std::regex uuid("[a-fA-F0-9]{8}-[a-fA-F0-9]{4}-[a-fA-F0-9]{4}-[a-fA-F0-9]{4}-[a-fA-F0-9]{12}");
            if (!std::regex_match(id, uuid) || entry.path().filename() != id + ".checkpoint.json" ||
                saved.at("persistence_policy") != "persistent_workspace")
                throw std::runtime_error("invalid registry identity or policy");
            std::string error;
            CreateStatus status;
            const auto session = OpenSession(saved.at("usd_file").get<std::string>(),
                saved.at("mode").get<idtx::dto::SessionMode>(), error, status,
                saved.at("auto_commit").get<bool>(), "persistent_workspace", saved.at("metadata"), saved);
            if (!session) throw std::runtime_error(error);
            // Active connections and live participant state are deliberately empty.
            IDTX_LOG(IDTX_INFO, "Restored workspace session {} at durable sequence {}.", id, session->durable_seq.load());
        }
        catch (const std::exception& e)
        {
            // Preserve corrupt or incompatible evidence for operator recovery.
            IDTX_LOG(IDTX_ERROR, "Cannot restore checkpoint '{}': {}", entry.path().string(), e.what());
        }
    }
}

nlohmann::json SessionManager::GetOperationStatus(const std::string& session_id, const std::string& operation_id) const
{
    const auto session = Get(session_id);
    if (!session) return nullptr;
    std::lock_guard lock(session->persistence_mutex);
    for (const auto& receipt : session->operations)
        if (receipt.id == operation_id) return ReceiptJson(receipt);
    return nullptr;
}

SessionManager::CommitStatus SessionManager::SubmitCheckpointSessionCommand(
    const std::string& session_id, std::string& out_error, std::string& operation_id,
    const std::string& idempotency_key)
{
    const auto session = Get(session_id);
    if (!session) return CommitStatus::UnknownSession;
    if (idempotency_key.size() > 256)
    { out_error = "idempotency key exceeds 256 bytes"; return CommitStatus::InvalidRequest; }
    if (session->persistence_policy != "persistent_workspace")
    {
        out_error = "checkpoint requires persistent_workspace policy";
        return CommitStatus::InvalidRequest;
    }
    std::shared_future<CommitResult> future;
    {
        std::lock_guard lock(session->persistence_mutex);
        for (const auto& existing : session->operations)
        {
            if (!idempotency_key.empty() && existing.idempotency_key == idempotency_key)
            {
                if (existing.kind != "checkpoint")
                { out_error = "idempotency key reused for a different operation"; return CommitStatus::InvalidRequest; }
                operation_id = existing.id;
                future = existing.result;
                break;
            }
        }
        if (!future.valid())
        {
            while (session->operations.size() >= 128 &&
                session->operations.front().result.wait_for(std::chrono::seconds{0}) == std::future_status::ready)
                session->operations.pop_front();
            if (session->operations.size() >= 128)
            { out_error = "operation retention capacity reached"; return CommitStatus::Unavailable; }
            auto promise = std::make_shared<std::promise<CommitResult>>();
            future = promise->get_future().share();
            operation_id = idtx::utils::GenerateUuidV4();
            if (Submit(*session, FlushCommand{promise}) != SubmitStatus::Accepted)
            { out_error = "session queue unavailable"; return CommitStatus::Unavailable; }
            session->operations.push_back({operation_id, "checkpoint", idempotency_key, {}, future});
        }
    }
    if (future.wait_for(kCommitTimeout) != std::future_status::ready) return CommitStatus::Pending;
    try
    {
        const auto& result = future.get();
        out_error = result.error;
        return result.status;
    }
    catch (const std::future_error&) { out_error = "checkpoint outcome unknown"; return CommitStatus::WriteFailed; }
}
}
