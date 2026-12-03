// SPDX-FileCopyrightText: 2026 SAP SE or an SAP affiliate company and idtx-core contributors
// SPDX-License-Identifier: Apache-2.0
#include "thirdparty/doctest/doctest.h"
#include <fstream>
#include <limits>
#include <mutex>
#include <idtx/proto/base.pb.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usdUtils/usdzPackage.h>
#include "session/SessionManager.h"
#include "session/EmbeddedContent.h"
#include "support/ProtoHelpers.h"
#include "utils/Uuid.h"

namespace {
struct RecordingSocket : crow::websocket::connection {
    std::mutex mutex;
    std::vector<idtxcore::BaseMessage> messages;
    void send_binary(std::string data) override {
        std::lock_guard lock(mutex);
        idtxcore::BaseMessage message;
        REQUIRE(message.ParseFromString(data));
        messages.push_back(std::move(message));
    }
    void send_text(std::string) override {}
    void send_ping(std::string) override {}
    void send_pong(std::string) override {}
    void close(const std::string&,uint16_t) override {}
    std::string get_remote_ip() override { return "127.0.0.1"; }
    std::string get_subprotocol() const override { return ""; }
};
struct EmbeddedFixture {
    std::filesystem::path directory = std::filesystem::temp_directory_path() / ("idtx-embedded-"+idtx::utils::GenerateUuidV4());
    std::unique_ptr<idtx::session::SessionManager> manager;
    RecordingSocket socket;
    std::shared_ptr<idtx::session::Session> session;
    std::string member_id;
    explicit EmbeddedFixture(idtx::dto::SessionMode mode=idtx::dto::SessionMode::CollaborativeEdit,
                             bool managed=false, const std::string& persistence="ephemeral") {
        std::filesystem::create_directories(directory/"uploads");
        idtx::session::CollaborationContract contract;
        contract.owner="alice"; contract.mode=mode;
        contract.SetAcl({{"reader",{{"read",true}}}});
        std::string file="world.usda";
        if (managed) {
            bool replayed=false;
            const auto stage=idtx::session::StageCatalog(Locator()).Create("alice",
                {{"name","Embedded world"},{"acl",contract.Metadata().at("acl")}},"embedded-world",replayed);
            file=stage.at("usd_file").get<std::string>();
            contract.stage_id=stage.at("stage_id").get<std::string>();
        }
        std::ofstream(directory/"uploads"/file) << "#usda 1.0\n(defaultPrim = \"World\")\ndef Xform \"World\" {\n def Cube \"Cube\" {}\n}\n";
        manager=std::make_unique<idtx::session::SessionManager>(Locator());
        std::string error;
        auto status=idtx::session::SessionManager::CreateStatus::Ok;
        session=manager->Create(file,mode,error,status,false,persistence,contract.Metadata());
        REQUIRE_MESSAGE(session,error);
        auto member=session->collaboration->Join("alice",contract.Now()+3600,mode,{},"observer",error);
        REQUIRE(member); member_id=member->id;
        REQUIRE(session->collaboration->Bind(1,member_id,"alice",contract.Now()+3600,error));
        REQUIRE(manager->AttachClient(session->id,1,&socket)==idtx::session::SessionManager::AttachStatus::Ok);
    }
    ~EmbeddedFixture() {
        if(session) manager->DetachClient(*session,1);
        session.reset(); manager.reset();
        std::error_code ec; std::filesystem::remove_all(directory,ec);
    }
    void Wait() { session->commands->WaitIdle(); }
    idtx::utils::UsdFileLocator Locator() const {
        return idtx::utils::UsdFileLocator((directory/"uploads").string(),(directory/"sessions").string());
    }
    idtxcore::CreatePrimRequest CreateRequest() {
        idtxcore::CreatePrimRequest r; r.set_parent_path("/World"); r.set_type(idtxcore::PRIM_TYPE_SPHERE); return r;
    }
};
}

TEST_CASE("embedded commands enforce root role and revocation before mutation") {
    for(const auto mode:{idtx::dto::SessionMode::CollaborativeEdit,idtx::dto::SessionMode::CollaborativeRuntime}) {
        EmbeddedFixture f(mode);
        f.manager->SubmitSetPrimActiveCommand(f.session->id,"/World",false,1,1); f.Wait();
        REQUIRE(f.socket.messages.back().has_ack());
        CHECK(f.socket.messages.back().ack().error()=="protected_root");
        CHECK(f.session->stage->GetPrimAtPath(pxr::SdfPath("/World")).IsActive());
        std::string error;
        const auto reader=f.session->collaboration->Join("reader",idtx::session::CollaborationContract::Now()+60,mode,{},"observer",error);
        REQUIRE(reader);
        REQUIRE(f.session->collaboration->Bind(2,reader->id,"reader",reader->expires_at,error));
        f.manager->SubmitCreatePrimCommand(f.session->id,f.CreateRequest(),2,1); f.Wait();
        CHECK_FALSE(f.session->stage->GetPrimAtPath(pxr::SdfPath("/World/Sphere")));
        f.session->commands->Pause(); f.session->commands->WaitIdle();
        f.manager->SubmitCreatePrimCommand(f.session->id,f.CreateRequest(),1,2);
        REQUIRE(f.session->collaboration->Revoke(f.member_id));
        f.session->commands->Resume(); f.Wait();
        CHECK_FALSE(f.session->stage->GetPrimAtPath(pxr::SdfPath("/World/Sphere")));
        CHECK(f.session->server_seq.load()==0);
    }
}

TEST_CASE("embedded creation echoes canonical identity and retains deduplicated receipt") {
    EmbeddedFixture f;
    auto request=f.CreateRequest();
    f.manager->SubmitCreatePrimCommand(f.session->id,request,1,10); f.Wait();
    REQUIRE(f.socket.messages.size()==2);
    CHECK(f.socket.messages[0].create_prim_broadcast().prim_name()=="Sphere");
    CHECK(f.socket.messages[0].origin_membership_id()==f.member_id);
    CHECK(f.socket.messages[0].request_id()==10);
    CHECK(f.socket.messages[0].epoch()==f.session->epoch);
    f.manager->SubmitCreatePrimCommand(f.session->id,request,1,10); f.Wait();
    REQUIRE(f.socket.messages.size()==3);
    CHECK(f.socket.messages[2].mutation_receipt().canonical_frames(0)==f.socket.messages[0].SerializeAsString());
    CHECK(f.session->server_seq.load()==1);
    CHECK_FALSE(f.session->stage->GetPrimAtPath(pxr::SdfPath("/World/Sphere_1")));
    request.set_type(idtxcore::PRIM_TYPE_CUBE);
    f.manager->SubmitCreatePrimCommand(f.session->id,request,1,10); f.Wait();
    CHECK(f.socket.messages.back().ack().error()=="request_id_reused");
    request.mutable_matrix()->set_m00(std::numeric_limits<double>::quiet_NaN());
    f.manager->SubmitCreatePrimCommand(f.session->id,request,1,11); f.Wait();
    CHECK(f.socket.messages.back().ack().error()=="invalid_value");
    CHECK(f.session->server_seq.load()==1);
}

TEST_CASE("embedded attributes retain typed partial results and snapshot epoch") {
    EmbeddedFixture f;
    idtxcore::SetPrimAttributesRequest request;
    request.set_prim_path("/World/Cube");
    auto* size=request.add_attributes(); size->set_name("size"); size->set_type_name("double"); size->mutable_value()->add_doubles(4);
    auto* script=request.add_attributes(); script->set_name("script:source"); script->set_type_name("string"); script->mutable_value()->add_strings("untrusted");
    f.manager->SubmitSetPrimAttributesCommand(f.session->id,request,1,1); f.Wait();
    REQUIRE(f.socket.messages.size()==2);
    const auto& attributes=f.socket.messages[0].set_prim_attributes_broadcast().attributes();
    REQUIRE(attributes.size()==2);
    CHECK(attributes[0].name()=="size");
    CHECK(attributes[1].name()=="extent");
    REQUIRE(attributes[1].value().doubles_size()==6);
    CHECK(attributes[1].value().doubles(0)==doctest::Approx(-2));
    CHECK(attributes[1].value().doubles(5)==doctest::Approx(2));
    const auto& ack=f.socket.messages[1].set_prim_attributes_ack();
    REQUIRE(ack.failed_size()==1);
    CHECK(ack.failed(0).reason()==idtxcore::ATTRIBUTE_FAILURE_CONTENT_POLICY);
    CHECK(f.socket.messages[0].request_id()==1);
    f.manager->SubmitSetPrimActiveCommand(f.session->id,"/World/Cube",false,1,2); f.Wait();
    f.manager->SubmitSnapshotRequestCommand(f.session->id,1,3); f.Wait();
    REQUIRE(f.socket.messages.back().has_snapshot_complete());
    CHECK(f.socket.messages.back().snapshot_complete().epoch()==f.session->epoch);
    CHECK_FALSE(f.socket.messages.back().snapshot_complete().base_revision().empty());
    CHECK(f.socket.messages.back().request_id()==3);
}

TEST_CASE("embedded initial attributes obey the content policy and creation stays atomic")
{
    for (const auto mode : {idtx::dto::SessionMode::CollaborativeEdit,
                            idtx::dto::SessionMode::CollaborativeRuntime})
    {
        CAPTURE(mode);
        EmbeddedFixture f(mode);
        const std::vector<idtxcore::PrimAttribute> invalid = {
            idtx::tests::MakeStringAttr("script:source", "string", {"untrusted"}),
            idtx::tests::MakeStringAttr("length", "asset", {"./world.usda"}),
            idtx::tests::MakeStringAttr("radius", "string", {"large"}),
        };
        std::uint64_t id = 0;
        for (const auto& attribute : invalid)
        {
            CAPTURE(attribute.name());
            auto request = f.CreateRequest();
            *request.add_attributes() = idtx::tests::MakeDoubleAttr(
                "primvars:displayColor", "color3f", {0, 1, 0}, true);
            *request.add_attributes() = attribute;
            REQUIRE(f.manager->SubmitCreatePrimCommand(f.session->id, request, 1, ++id) ==
                    idtx::session::SessionManager::SubmitStatus::Accepted);
            f.Wait();
            REQUIRE(f.socket.messages.size() == id); // just one failure Ack, no creation echo
            const auto& response = f.socket.messages.back();
            REQUIRE(response.has_ack());
            CHECK_FALSE(response.ack().ok());
            CHECK(response.ack().error() == "invalid_attribute");
            CHECK(response.request_id() == id);
            CHECK(response.origin_membership_id() == f.member_id);
            CHECK(response.epoch() == f.session->epoch);
            CHECK(f.session->stage->GetSessionLayer()->IsEmpty());
            CHECK_FALSE(f.session->stage->GetPrimAtPath(pxr::SdfPath("/World/Sphere")));
            CHECK(f.session->server_seq.load() == 0);
            CHECK_FALSE(f.session->dirty.load());
        }

        auto request = f.CreateRequest();
        *request.add_attributes() = idtx::tests::MakeDoubleAttr("radius", "double", {2});
        const auto before = f.socket.messages.size();
        REQUIRE(f.manager->SubmitCreatePrimCommand(f.session->id, request, 1, ++id) ==
                idtx::session::SessionManager::SubmitStatus::Accepted);
        f.Wait();
        REQUIRE(f.socket.messages.size() == before + 2);
        const auto created = f.socket.messages[before];
        REQUIRE(created.has_create_prim_broadcast());
        CHECK(created.create_prim_broadcast().radius() == doctest::Approx(2));
        REQUIRE(created.create_prim_broadcast().attributes_size() == 2);
        CHECK(created.create_prim_broadcast().attributes(0).name() == "radius");
        CHECK(created.create_prim_broadcast().attributes(1).name() == "extent");
        CHECK(f.socket.messages.back().ack().ok());
        CHECK(f.session->server_seq.load() == 1);

        f.manager->SubmitCreatePrimCommand(f.session->id, request, 1, id);
        f.Wait();
        REQUIRE(f.socket.messages.back().has_mutation_receipt());
        const auto& receipt = f.socket.messages.back().mutation_receipt();
        REQUIRE(receipt.canonical_frames_size() == 2);
        CHECK(receipt.canonical_frames(0) == created.SerializeAsString());
        CHECK(f.session->server_seq.load() == 1);
        CHECK_FALSE(f.session->stage->GetPrimAtPath(pxr::SdfPath("/World/Sphere_1")));
    }
}

TEST_CASE("embedded schema commands enforce profile permissions and queued revocation")
{
    for (const auto mode : {idtx::dto::SessionMode::CollaborativeEdit,
                            idtx::dto::SessionMode::CollaborativeRuntime})
    {
        CAPTURE(mode);
        EmbeddedFixture f(mode);
        idtxcore::SetPrimApiSchemasRequest request;
        request.set_prim_path("/World/Cube");
        *request.add_operations() = idtx::tests::MakeApiSchemaListOperation(
            idtxcore::API_SCHEMA_LIST_OP_PREPENDED, {"MotionAPI"});
        *request.add_operations() = idtx::tests::MakeApiSchemaListOperation(
            idtxcore::API_SCHEMA_LIST_OP_EXPLICIT, {});

        const auto check_rejection = [&](idtxcore::ApiSchemaFailureReason reason,
                                          const std::string& detail, const std::string& member) {
            const auto before = f.socket.messages.size();
            REQUIRE(f.manager->SubmitSetPrimApiSchemasCommand(f.session->id, request, 1, 1) ==
                    idtx::session::SessionManager::SubmitStatus::Accepted);
            f.Wait();
            REQUIRE(f.socket.messages.size() == before + 1);
            const auto& response = f.socket.messages.back();
            REQUIRE(response.has_set_prim_api_schemas_ack());
            CHECK(response.request_id() == 1);
            CHECK(response.origin_membership_id() == member);
            CHECK(response.epoch() == f.session->epoch);
            CHECK(response.server_seq() == 0);
            const auto& ack = response.set_prim_api_schemas_ack();
            REQUIRE(ack.failed_size() == 2);
            for (const auto& error : ack.failed())
            {
                CHECK(error.reason() == reason);
                CHECK(error.detail() == detail);
            }
            CHECK(ack.failed(0).operation_index() == 0);
            CHECK(ack.failed(0).has_schema_index());
            CHECK(ack.failed(1).operation_index() == 1);
            CHECK_FALSE(ack.failed(1).has_schema_index());
            CHECK(f.session->stage->GetSessionLayer()->IsEmpty());
            CHECK(f.session->server_seq.load() == 0);
            CHECK_FALSE(f.session->dirty.load());
        };
        request.set_prim_path("/World");
        check_rejection(idtxcore::API_SCHEMA_FAILURE_CONTENT_POLICY, "protected_root", f.member_id);
        request.set_prim_path("/WorldExtra/Cube");
        check_rejection(idtxcore::API_SCHEMA_FAILURE_CONTENT_POLICY, "protected_root", f.member_id);
        request.set_prim_path("/World/Cube");

        std::string error;
        const auto reader = f.session->collaboration->Join(
            "reader", idtx::session::CollaborationContract::Now() + 60, mode, {}, "observer", error);
        REQUIRE(reader);
        f.session->collaboration->Unbind(1);
        REQUIRE(f.session->collaboration->Bind(1, reader->id, "reader", reader->expires_at, error));
        check_rejection(idtxcore::API_SCHEMA_FAILURE_PERMISSION_DENIED, "permission_denied", reader->id);

        f.session->collaboration->Unbind(1);
        REQUIRE(f.session->collaboration->Bind(
            1, f.member_id, "alice", idtx::session::CollaborationContract::Now() + 60, error));
        const auto before = f.socket.messages.size();
        f.session->commands->Pause();
        f.manager->SubmitSetPrimApiSchemasCommand(f.session->id, request, 1, 2);
        const bool revoked = f.session->collaboration->Revoke(f.member_id);
        f.session->commands->Resume();
        f.Wait();
        CHECK(revoked);
        CHECK(f.socket.messages.size() == before);
        CHECK(f.session->stage->GetSessionLayer()->IsEmpty());
        CHECK(f.session->server_seq.load() == 0);
    }
}

TEST_CASE("embedded references and payloads sync schema edits across snapshot recovery and commit")
{
    using Manager = idtx::session::SessionManager;
    for (const auto mode : {idtx::dto::SessionMode::CollaborativeEdit,
                            idtx::dto::SessionMode::CollaborativeRuntime})
    for (const auto ref_type : {idtxcore::PRIM_REF_REFERENCE, idtxcore::PRIM_REF_PAYLOAD})
    for (const std::string extension : {"usda", "usdz"})
    {
        CAPTURE(mode);
        CAPTURE(ref_type);
        CAPTURE(extension);
        EmbeddedFixture f(mode, true, "persistent_workspace");
        const auto assets = f.directory / "uploads/assets";
        std::filesystem::create_directories(assets);
        std::ofstream(assets / "mesh.usda") <<
            "#usda 1.0\n(defaultPrim = \"Model\")\ndef Xform \"Model\" {\n def Mesh \"Geometry\" {}\n}\n";
        std::ofstream(assets / "chair.usda") <<
            "#usda 1.0\n(defaultPrim = \"Asset\")\ndef Xform \"Asset\" "
            "(prepend references = @./mesh.usda@) {}\n";
        if (extension == "usdz")
            REQUIRE(pxr::UsdUtilsCreateNewUsdzPackage(pxr::SdfAssetPath((assets / "chair.usda").generic_string()),
                                                     (assets / "chair.usdz").generic_string()));

        idtxcore::CreatePrimRequest request;
        request.set_parent_path("/World");
        request.set_type(idtxcore::PRIM_TYPE_REF);
        request.set_ref_type(ref_type);
        const std::string suffix = ref_type == idtxcore::PRIM_REF_REFERENCE ? "</Asset>" : "";
        request.set_reference_path("/assets/chair." + extension + suffix);
        auto* transform = request.mutable_seperate();
        transform->mutable_translation()->set_x(3);
        transform->mutable_scale()->set_x(1);
        transform->mutable_scale()->set_y(1);
        transform->mutable_scale()->set_z(1);
        *request.add_attributes() = idtx::tests::MakeStringAttr("visibility", "token", {"inherited"});
        REQUIRE(f.manager->SubmitCreatePrimCommand(f.session->id, request, 1, 1) == Manager::SubmitStatus::Accepted);
        f.Wait();
        REQUIRE(f.socket.messages.size() == 2);
        const auto created = f.socket.messages[0];
        REQUIRE(created.has_create_prim_broadcast());
        const auto& broadcast = created.create_prim_broadcast();
        CHECK(broadcast.prim_name() == "chair");
        CHECK(broadcast.type() == idtxcore::PRIM_TYPE_REF);
        CHECK(broadcast.ref_type() == ref_type);
        CHECK(broadcast.reference_path() == "../assets/chair." + extension + suffix);
        CHECK(created.request_id() == 1);
        CHECK(created.origin_membership_id() == f.member_id);
        CHECK(created.epoch() == f.session->epoch);
        CHECK(created.server_seq() == 1);
        REQUIRE(f.socket.messages[1].ack().ok());
        const pxr::SdfPath mesh_path("/World/chair/Geometry");
        REQUIRE(f.session->stage->GetPrimAtPath(mesh_path));
        CHECK(f.session->used_layers.size() >= 4); // root, sidecar, asset and its dependency

        REQUIRE(f.manager->SubmitCreatePrimCommand(f.session->id, request, 1, 1) == Manager::SubmitStatus::Accepted);
        f.Wait();
        REQUIRE(f.socket.messages.back().has_mutation_receipt());
        CHECK(f.socket.messages.back().mutation_receipt().canonical_frames(0) == created.SerializeAsString());
        CHECK_FALSE(f.session->stage->GetPrimAtPath(pxr::SdfPath("/World/chair_1")));
        CHECK(f.session->server_seq.load() == 1);

        idtxcore::SetPrimApiSchemasRequest schemas;
        schemas.set_prim_path(mesh_path.GetString());
        *schemas.add_operations() = idtx::tests::MakeApiSchemaListOperation(
            idtxcore::API_SCHEMA_LIST_OP_PREPENDED, {"PhysicsCollisionAPI", "UnregisteredEmbeddedTestAPI"});
        const auto before_schema = f.socket.messages.size();
        REQUIRE(f.manager->SubmitSetPrimApiSchemasCommand(f.session->id, schemas, 1, 2) == Manager::SubmitStatus::Accepted);
        f.Wait();
        REQUIRE(f.socket.messages.size() == before_schema + 2);
        const auto schema_frame = f.socket.messages[before_schema];
        REQUIRE(schema_frame.has_set_prim_api_schemas_broadcast());
        CHECK(schema_frame.request_id() == 2);
        CHECK(schema_frame.origin_membership_id() == f.member_id);
        CHECK(schema_frame.epoch() == f.session->epoch);
        CHECK(schema_frame.server_seq() == 2);
        const auto& schema_ack = f.socket.messages.back().set_prim_api_schemas_ack();
        REQUIRE(schema_ack.failed_size() == 1);
        CHECK(schema_ack.failed(0).name() == "UnregisteredEmbeddedTestAPI");
        CHECK(schema_ack.failed(0).reason() == idtxcore::API_SCHEMA_FAILURE_UNKNOWN_SCHEMA);
        CHECK(f.session->stage->GetPrimAtPath(mesh_path).GetAppliedSchemas() ==
              pxr::TfTokenVector{pxr::TfToken("PhysicsCollisionAPI")});

        REQUIRE(f.manager->SubmitSetPrimApiSchemasCommand(f.session->id, schemas, 1, 2) == Manager::SubmitStatus::Accepted);
        f.Wait();
        REQUIRE(f.socket.messages.back().has_mutation_receipt());
        const auto& receipt = f.socket.messages.back().mutation_receipt();
        REQUIRE(receipt.canonical_frames_size() == 2);
        CHECK(receipt.canonical_frames(0) == schema_frame.SerializeAsString());
        CHECK(f.session->server_seq.load() == 2);

        const auto before_snapshot = f.socket.messages.size();
        REQUIRE(f.manager->SubmitSnapshotRequestCommand(f.session->id, 1, 3) == Manager::SubmitStatus::Accepted);
        f.Wait();
        REQUIRE(f.socket.messages.size() > before_snapshot + 2);
        const auto& snapshot_create = f.socket.messages[before_snapshot].create_prim_broadcast();
        CHECK(snapshot_create.reference_path() == broadcast.reference_path());
        CHECK(snapshot_create.ref_type() == ref_type);
        const auto& snapshot_schema = f.socket.messages[before_snapshot + 1].set_prim_api_schemas_broadcast();
        CHECK(snapshot_schema.prim_path() == mesh_path.GetString());
        CHECK(snapshot_schema.replace());
        REQUIRE(snapshot_schema.operations_size() == 1);
        CHECK(snapshot_schema.operations(0).schemas(0) == "PhysicsCollisionAPI");
        REQUIRE(f.socket.messages.back().has_snapshot_complete());
        CHECK(f.socket.messages.back().snapshot_complete().epoch() == f.session->epoch);
        CHECK(f.socket.messages.back().server_seq() == 2);

        std::string error, operation;
        REQUIRE_MESSAGE(f.manager->SubmitCheckpointSessionCommand(f.session->id, error, operation, "save-import") ==
                        Manager::CommitStatus::Ok, error);
        const auto session_id = f.session->id;
        const auto epoch = f.session->epoch;
        f.manager->DetachClient(*f.session, 1);
        f.session.reset();
        f.manager.reset();
        f.manager = std::make_unique<Manager>(f.Locator());
        f.session = f.manager->Get(session_id);
        REQUIRE(f.session);
        CHECK(f.session->epoch != epoch);
        CHECK(f.session->server_seq.load() == 2);
        CHECK(f.session->durable_seq.load() == 2);
        CHECK_FALSE(f.session->collaboration->MembershipFor(1));
        const auto restored_mesh = f.session->stage->GetPrimAtPath(mesh_path);
        REQUIRE(restored_mesh);
        CHECK(restored_mesh.GetAppliedSchemas() == pxr::TfTokenVector{pxr::TfToken("PhysicsCollisionAPI")});

        REQUIRE_MESSAGE(f.manager->SubmitCommitSessionCommand(f.session->id, error, f.session->base_revision) ==
                        Manager::CommitStatus::Ok, error);
        idtx::session::StageCatalog catalog(f.Locator());
        const auto listed = catalog.List("alice", "", 0, 50, true);
        REQUIRE(listed.at("stages").size() == 1);
        CHECK(listed.at("stages").at(0).at("stage_id") == f.session->collaboration->stage_id);
        bool replayed = false;
        const auto replay = catalog.Create("alice",
            {{"name", "Embedded world"}, {"acl", f.session->collaboration->Metadata().at("acl")}},
            "embedded-world", replayed);
        CHECK(replayed);
        CHECK(replay.at("eligible").get<bool>());

        auto status = Manager::CreateStatus::Ok;
        const auto reopened = f.manager->Create(f.session->usd_file, mode, error, status, false,
                                                "ephemeral", f.session->collaboration->Metadata());
        REQUIRE_MESSAGE(reopened, error);
        const auto mesh = reopened->stage->GetPrimAtPath(mesh_path);
        REQUIRE(mesh);
        CHECK(mesh.GetAppliedSchemas() == pxr::TfTokenVector{pxr::TfToken("PhysicsCollisionAPI")});
    }
}

TEST_CASE("embedded asset creation rejects invalid paths and ineligible dependencies atomically")
{
    using Manager = idtx::session::SessionManager;
    for (const auto mode : {idtx::dto::SessionMode::CollaborativeEdit,
                            idtx::dto::SessionMode::CollaborativeRuntime})
    for (const auto ref_type : {idtxcore::PRIM_REF_REFERENCE, idtxcore::PRIM_REF_PAYLOAD})
    {
        CAPTURE(mode);
        CAPTURE(ref_type);
        EmbeddedFixture f(mode);
        const auto assets = f.directory / "uploads/assets";
        std::filesystem::create_directories(assets);
        std::ofstream(f.directory / "secret.usda") <<
            "#usda 1.0\n(defaultPrim = \"Secret\")\ndef Xform \"Secret\" {}\n";
        const auto write_reference = [&](const std::string& name, const std::string& target) {
            std::ofstream(assets / name) << "#usda 1.0\n(defaultPrim = \"Asset\")\ndef Xform \"Asset\" "
                "(prepend references = @" << target << "@) {}\n";
        };
        write_reference("escaped.usda", "../../secret.usda");
        write_reference("missing.usda", "./absent.usda");
        bool replayed = false;
        const auto managed = idtx::session::StageCatalog(f.Locator()).Create(
            "bob", {{"name", "Private asset"}}, "private-asset", replayed);
        const auto managed_file = managed.at("usd_file").get<std::string>();
        write_reference("managed.usda", "../" + managed_file);

        const std::vector<std::pair<std::string, std::string>> invalid = {
            {"assets/escaped.usda", "invalid_reference"},
            {"../secret.usda", "invalid_reference"},
            {"/world.usda", "invalid_reference"},
            {"/assets/absent.usda", "invalid_reference"},
            {"/assets/escaped.usda</Absent>", "invalid_reference"},
            {"/assets/escaped.usda", "asset_not_eligible"},
            {"/assets/missing.usda", "asset_not_eligible"},
            {"/assets/managed.usda", "asset_not_eligible"},
            {"/" + managed_file, "asset_not_eligible"},
        };
        std::uint64_t id = 0;
        for (const auto& [path, expected] : invalid)
        {
            CAPTURE(path);
            idtxcore::CreatePrimRequest request;
            request.set_parent_path("/World");
            request.set_type(idtxcore::PRIM_TYPE_REF);
            request.set_ref_type(ref_type);
            request.set_reference_path(path);
            REQUIRE(f.manager->SubmitCreatePrimCommand(f.session->id, request, 1, ++id) == Manager::SubmitStatus::Accepted);
            f.Wait();
            REQUIRE(f.socket.messages.size() == id);
            const auto& response = f.socket.messages.back();
            REQUIRE(response.has_ack());
            CHECK_FALSE(response.ack().ok());
            CHECK(response.ack().error() == expected);
            CHECK(response.request_id() == id);
            CHECK(response.origin_membership_id() == f.member_id);
            CHECK(response.epoch() == f.session->epoch);
            CHECK(f.session->stage->GetSessionLayer()->IsEmpty());
            CHECK(f.session->server_seq.load() == 0);
            CHECK_FALSE(f.session->dirty.load());
        }
        CHECK_FALSE(pxr::SdfLayer::Find((f.directory / "secret.usda").generic_string()));
    }
}

TEST_CASE("embedded content eligibility rejects root sublayers before stage open") {
    auto layer=pxr::SdfLayer::CreateAnonymous();
    const idtx::utils::UsdFileLocator locator;
    REQUIRE(layer->ImportFromString("#usda 1.0\ndef Xform \"World\" {}\n"));
    CHECK(idtx::session::EmbeddedLayerEligibility(layer,locator).empty());
    layer->SetSubLayerPaths({"outside.usda"});
    CHECK(idtx::session::EmbeddedLayerEligibility(layer,locator)=="composition_not_allowed");
}

TEST_CASE("operation evidence evicts results without allowing duplicate application") {
    idtx::session::OperationEvidence evidence;
    for(std::uint64_t id=1;id<=1025;++id) {
        CHECK(evidence.Begin("member",id,"create").status==idtx::session::OperationEvidence::Status::New);
        evidence.Record("member",id,"receipt",true);
    }
    CHECK(evidence.Begin("member",1,"create").status==idtx::session::OperationEvidence::Status::Expired);
    CHECK(evidence.Begin("member",1025,"create").frames==std::vector<std::string>{"receipt"});
    CHECK(evidence.Begin("member",1025,"other").status==idtx::session::OperationEvidence::Status::Reused);
    REQUIRE(evidence.Begin("owned",1,"create","alice").status==idtx::session::OperationEvidence::Status::New);
    evidence.Record("owned",1,"receipt",true);
    idtx::session::OperationEvidence restored;
    restored.Restore(evidence.Snapshot());
    CHECK(restored.Lookup("bob","owned",1).is_null());
    CHECK(restored.Lookup("alice","owned",1).at("status")=="complete");
    CHECK(restored.Begin("owned",1,"create","alice").status==idtx::session::OperationEvidence::Status::Replay);
}
