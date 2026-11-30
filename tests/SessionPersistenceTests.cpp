// SPDX-FileCopyrightText: 2026 SAP SE or an SAP affiliate company and idtx-core contributors
// SPDX-License-Identifier: Apache-2.0
#include "thirdparty/doctest/doctest.h"

#include <filesystem>
#include <fstream>
#include <pxr/usd/sdf/types.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/attribute.h>
#include "session/SessionManager.h"
#include "session/SessionPersistence.h"
#include "session/AuthoringContext.h"
#include "support/UsdFixture.h"
#include "utils/Uuid.h"

namespace
{
struct Workspace
{
    std::filesystem::path root = std::filesystem::temp_directory_path() / ("idtx_persistence_" + idtx::utils::GenerateUuidV4());
    Workspace()
    {
        std::filesystem::create_directories(root / "uploads");
        idtx::tests::WriteCubeUsda(root / "uploads/cube.usda");
    }
    ~Workspace() { std::error_code ec; std::filesystem::remove_all(root, ec); }
    idtx::utils::UsdFileLocator Locator() const
    { return idtx::utils::UsdFileLocator((root / "uploads").string(), (root / "sessions").string()); }
};
using Manager = idtx::session::SessionManager;
using Mode = idtx::dto::SessionMode;
std::shared_ptr<idtx::session::Session> Create(Manager& manager, Mode mode = Mode::CollaborativeEdit)
{
    std::string error;
    Manager::CreateStatus status;
    auto session = manager.Create("cube.usda", mode, error, status, false, "persistent_workspace");
    REQUIRE_MESSAGE(session, error);
    return session;
}
}

TEST_CASE("persistent checkpoint recovers inactive typed content, identity and sequence without publishing")
{
    Workspace workspace;
    std::string id, epoch, revision;
    {
        Manager manager(workspace.Locator(), std::chrono::seconds{1});
        auto session = Create(manager, Mode::CollaborativeRuntime);
        id = session->id; epoch = session->epoch; revision = session->base_revision;
        {
            idtx::session::AuthoringContext context;
            context.session = session.get();
            idtx::session::AuthoringScope scope(context);
            auto prim = session->stage->DefinePrim(pxr::SdfPath("/Root/Created"), pxr::TfToken("Xform"));
            REQUIRE(prim);
            REQUIRE(prim.CreateAttribute(pxr::TfToken("label"), pxr::SdfValueTypeNames->String).Set(std::string("saved")));
            REQUIRE(prim.SetActive(false));
        }
        session->server_seq.store(42);
        session->dirty.store(true);
        std::string error, operation;
        CHECK(manager.SubmitCheckpointSessionCommand(id, error, operation, "save-1") == Manager::CommitStatus::Ok);
        CHECK(session->durable_seq.load() == 42);
        CHECK(manager.GetOperationStatus(id, operation)["status"] == "completed");
        std::string same_operation;
        CHECK(manager.SubmitCheckpointSessionCommand(id, error, same_operation, "save-1") == Manager::CommitStatus::Ok);
        CHECK(same_operation == operation);
        CHECK(idtx::session::SessionPersistence::SourceRevision(workspace.root / "uploads/cube.usda") == revision);
        CHECK_FALSE(idtx::tests::PrimExistsInFile(workspace.root / "uploads/cube.usda", "/Root/Created"));
        session->empty_since = std::chrono::steady_clock::now() - std::chrono::seconds{100};
        CHECK(manager.ReapIdleSessions() == 0);
    }
    {
        Manager restored(workspace.Locator());
        auto session = restored.Get(id);
        REQUIRE(session);
        CHECK(session->mode == Mode::CollaborativeRuntime);
        CHECK(session->epoch != epoch);
        CHECK(session->base_revision == revision);
        CHECK(session->server_seq.load() == 42);
        CHECK(session->durable_seq.load() == 42);
        CHECK(session->clients.empty());
        auto prim = session->stage->GetPrimAtPath(pxr::SdfPath("/Root/Created"));
        REQUIRE(prim);
        CHECK_FALSE(prim.IsActive());
        std::string label;
        REQUIRE(prim.GetAttribute(pxr::TfToken("label")).Get(&label));
        CHECK(label == "saved");
        REQUIRE(restored.Destroy(id));
    }
    Manager ended(workspace.Locator());
    CHECK(ended.List().empty());
}

TEST_CASE("workspace publish conflicts preserve the other session and operation receipt")
{
    Workspace workspace;
    Manager manager(workspace.Locator());
    auto first = Create(manager);
    auto second = Create(manager);
    const auto base = first->base_revision;
    for (const auto& [session, path] : std::vector<std::pair<std::shared_ptr<idtx::session::Session>, const char*>>
            {{first, "/Root/First"}, {second, "/Root/Second"}})
    {
        idtx::session::AuthoringContext context;
        context.session = session.get();
        idtx::session::AuthoringScope scope(context);
        REQUIRE(session->stage->DefinePrim(pxr::SdfPath(path), pxr::TfToken("Xform")));
    }
    std::string error, operation;
    REQUIRE_MESSAGE(manager.SubmitCommitSessionCommand(first->id, error, base, &operation, "publish-first")
                    == Manager::CommitStatus::Ok, error);
    CHECK(manager.GetOperationStatus(first->id, operation)["status"] == "completed");
    CHECK(second->base_revision == base);
    CHECK(second->content_revision != base);
    CHECK(second->content_revision == first->base_revision);
    std::string replay;
    CHECK(manager.SubmitCommitSessionCommand(first->id, error, base, &replay, "publish-first") == Manager::CommitStatus::Ok);
    CHECK(replay == operation);
    CHECK(manager.SubmitCommitSessionCommand(second->id, error, base, &operation, "publish-second")
          == Manager::CommitStatus::SourceConflict);
    CHECK(manager.GetOperationStatus(second->id, operation)["status"] == "source_version_conflict");
    CHECK(second->stage->GetPrimAtPath(pxr::SdfPath("/Root/Second")));
    CHECK_FALSE(idtx::tests::PrimExistsInFile(workspace.root / "uploads/cube.usda", "/Root/Second"));
}

TEST_CASE("checkpoint recovery ignores interrupted temporary publication")
{
    Workspace workspace;
    std::string id;
    {
        Manager manager(workspace.Locator());
        id = Create(manager)->id;
    }
    const auto checkpoint = workspace.root / "sessions" / (id + ".checkpoint.json");
    std::ofstream(checkpoint.string() + ".tmp", std::ios::trunc) << "{partial";
    Manager manager(workspace.Locator());
    CHECK(manager.Get(id) != nullptr);
    CHECK(manager.List().size() == 1);
    std::string error;
    CHECK_FALSE(idtx::session::SessionPersistence::AtomicReplace(workspace.root / "missing.tmp", checkpoint, error));
    CHECK(idtx::session::SessionPersistence::ReadCheckpoint(checkpoint)["session_id"] == id);
}
